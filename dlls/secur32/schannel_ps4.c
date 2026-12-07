/*
 * OpenSSL-based implementation of the schannel (SSL/TLS) provider, for the PS4 (WinePS4).
 *
 * Copyright 2005 Juan Lang
 * Copyright 2008 Henri Verbeet
 * Copyright 2026 WinePS4
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

/*
 * Schannel's Unix half on the PS4 (WinePS4), on OpenSSL's libssl (the sysroot's OpenSSL 3.5, linked into
 * the app) in place of GnuTLS, which the PS4 hasn't got. Without it secur32 had no TLS at all ("no
 * schannel support, expect problems"): every WinHTTP, WinINet and Schannel HTTPS connection failed.
 *
 * The same calls as schannel_gnutls.c, each a TLS connection (SSL) on a BIO of its own that reads the
 * SecBuffers schannel.c hands over and writes into the ones it gets back (as GnuTLS's pull and push
 * functions). OpenSSL checks no certificate here: schannel.c's callers (WinHTTP, WinINet, programs) check
 * the server's chain through crypt32, on WinePS4's root certificates. OpenSSL's random numbers come from
 * the kernel (kern.arandom, ps4-kit's getrandom): the sysroot's OpenSSL reads /dev/urandom, which the
 * app may not open.
 *
 * Settings > Diagnostics > TLS log (WINEPS4_TLS_LOG=0: off): each connection's server, protocol and
 * cipher, or why it failed, in wine.log.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#ifdef __PS4_WINE__

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/types.h>
#ifdef HAVE_SYS_RANDOM_H
# include <sys/random.h>
#endif

/* (OpenSSL's types before wincrypt.h, whose X509_NAME and others are macros; RAND_set_rand_method is
 * deprecated in OpenSSL 3, still there) */
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "sspi.h"
#include "secur32_priv.h"

#include "wine/unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(secur32);

static int tls_log = 1;       /* Settings > Diagnostics > TLS log */
static char process_name[64]; /* (for the log) */
static BIO_METHOD *bio_method;

/* a credentials handle: the certificate and key (a server's, or a client's own) and the last context made
 * from them */
struct ps4_credentials
{
    X509           *cert;
    EVP_PKEY       *key;
    pthread_mutex_t lock;
    SSL_CTX        *ctx;
    DWORD           ctx_protocols;
    BOOL            ctx_server;
};

struct schan_buffers
{
    SIZE_T offset;
    SIZE_T limit;
    const SecBufferDesc *desc;
    int current_buffer_idx;
};

/* a session handle */
struct schan_transport
{
    SSL *ssl;
    struct schan_buffers in;
    struct schan_buffers out;
    BOOL server;
    BOOL dtls;
    unsigned int mtu;
    unsigned char *alpn;      /* a server's protocols for ALPN, in TLS's wire format */
    unsigned int alpn_len;
    char target[256];         /* the server's name (for SNI and the log) */
};

static inline struct schan_transport *transport_from_handle( UINT64 handle )
{
    return (struct schan_transport *)(ULONG_PTR)handle;
}

static inline struct ps4_credentials *creds_from_handle( UINT64 handle )
{
    return (struct ps4_credentials *)(ULONG_PTR)handle;
}

/* --- The SecBuffers (as schannel_gnutls.c's) --------------------------------------------------- */

static void init_schan_buffers(struct schan_buffers *s, const PSecBufferDesc desc)
{
    s->offset = 0;
    s->limit = ~0UL;
    s->desc = desc;
    s->current_buffer_idx = -1;
}

static int get_next_buffer(struct schan_buffers *s)
{
    if (s->current_buffer_idx == -1)
        return s->desc->cBuffers ? 0 : -1;
    if (s->current_buffer_idx == s->desc->cBuffers - 1)
        return -1;
    return s->current_buffer_idx + 1;
}

static char *get_buffer(struct schan_buffers *s, SIZE_T *count)
{
    SIZE_T max_count;
    PSecBuffer buffer;

    if (!s->desc)
    {
        TRACE("No desc\n");
        return NULL;
    }

    if (s->current_buffer_idx == -1)
    {
        /* Initial buffer */
        int buffer_idx = get_next_buffer(s);
        if (buffer_idx == -1)
        {
            TRACE("No next buffer\n");
            return NULL;
        }
        s->current_buffer_idx = buffer_idx;
    }

    buffer = &s->desc->pBuffers[s->current_buffer_idx];
    TRACE("Using buffer %d: cbBuffer %d, BufferType %#x, pvBuffer %p\n",
          s->current_buffer_idx, (unsigned)buffer->cbBuffer, (unsigned)buffer->BufferType, buffer->pvBuffer);

    max_count = buffer->cbBuffer - s->offset;
    if (s->limit != ~0UL && s->limit < max_count)
        max_count = s->limit;

    while (!max_count)
    {
        int buffer_idx;

        buffer_idx = get_next_buffer(s);
        if (buffer_idx == -1)
        {
            TRACE("No next buffer\n");
            return NULL;
        }
        s->current_buffer_idx = buffer_idx;
        s->offset = 0;
        buffer = &s->desc->pBuffers[buffer_idx];
        max_count = buffer->cbBuffer;
        if (s->limit != ~0UL && s->limit < max_count)
            max_count = s->limit;
    }

    if (*count > max_count)
        *count = max_count;
    if (s->limit != ~0UL)
        s->limit -= *count;

    return (char *)buffer->pvBuffer + s->offset;
}

/* --- The BIO: OpenSSL reads the input SecBuffers and writes into the output ones ---------------- */

static int bio_read( BIO *bio, char *data, int len )
{
    struct schan_transport *t = BIO_get_data( bio );
    SIZE_T count = len;
    char *b;

    BIO_clear_retry_flags( bio );
    if (len <= 0) return 0;
    if (!(b = get_buffer( &t->in, &count )))
    {
        BIO_set_retry_read( bio );
        return -1;
    }
    memcpy( data, b, count );
    t->in.offset += count;
    TRACE( "Read %lu bytes\n", (unsigned long)count );
    return count;
}

static int bio_write( BIO *bio, const char *data, int len )
{
    struct schan_transport *t = BIO_get_data( bio );
    int total = 0;

    BIO_clear_retry_flags( bio );
    while (total < len)
    {
        SIZE_T count = len - total;
        char *b = get_buffer( &t->out, &count );

        if (!b) break;
        memcpy( b, data + total, count );
        t->out.offset += count;
        total += count;
    }
    TRACE( "Wrote %d of %d bytes\n", total, len );
    if (!total && len)
    {
        BIO_set_retry_write( bio );
        return -1;
    }
    return total;
}

static int bio_puts( BIO *bio, const char *str )
{
    return bio_write( bio, str, strlen( str ) );
}

static long bio_ctrl( BIO *bio, int cmd, long num, void *ptr )
{
    struct schan_transport *t = BIO_get_data( bio );

    switch (cmd)
    {
    case BIO_CTRL_FLUSH:
        return 1;
    case BIO_CTRL_DGRAM_QUERY_MTU:
    case BIO_CTRL_DGRAM_GET_FALLBACK_MTU:
        return t && t->mtu ? t->mtu : 1200;  /* (GnuTLS's default) */
    case BIO_CTRL_DGRAM_GET_MTU_OVERHEAD:
        return 28;  /* (IPv4 and UDP) */
    default:
        return 0;
    }
}

static int bio_create( BIO *bio )
{
    BIO_set_init( bio, 1 );
    return 1;
}

static int bio_destroy( BIO *bio )
{
    BIO_set_data( bio, NULL );
    return 1;
}

/* --- Random numbers from the kernel ------------------------------------------------------------ */

static int ps4_rand_bytes( unsigned char *buf, int num )
{
    while (num > 0)
    {
        ssize_t got = getrandom( buf, num, 0 );
        if (got <= 0) return 0;
        buf += got;
        num -= got;
    }
    return 1;
}

static int ps4_rand_seed( const void *buf, int num ) { return 1; }
static int ps4_rand_add( const void *buf, int num, double entropy ) { return 1; }
static int ps4_rand_status( void ) { return 1; }

static const RAND_METHOD ps4_rand_method =
{
    ps4_rand_seed, ps4_rand_bytes, NULL, ps4_rand_add, ps4_rand_bytes, ps4_rand_status
};

/* --- The log ------------------------------------------------------------------------------------ */

static const char *log_name( const struct schan_transport *t )
{
    if (t->target[0]) return t->target;
    return t->server ? "(as a server)" : "(no server name)";
}

static void log_connection( const struct schan_transport *t )
{
    const unsigned char *alpn = NULL;
    unsigned int alpn_len = 0;

    TRACE( "%s: %s, %s\n", log_name( t ), SSL_get_version( t->ssl ), SSL_get_cipher_name( t->ssl ) );
    if (!tls_log) return;
    SSL_get0_alpn_selected( t->ssl, &alpn, &alpn_len );
    MESSAGE( "wineps4: tls: %s: %s %s, %s%s%.*s\n", process_name, log_name( t ), SSL_get_version( t->ssl ),
             SSL_get_cipher_name( t->ssl ), alpn_len ? ", ALPN " : "", (int)alpn_len, alpn ? (const char *)alpn : "" );
}

static void log_failure( const struct schan_transport *t, const char *what, int ssl_error )
{
    char reason[256];
    unsigned long error = ERR_get_error();

    if (error) ERR_error_string_n( error, reason, sizeof(reason) );
    else snprintf( reason, sizeof(reason), "OpenSSL error %d", ssl_error );
    ERR_clear_error();
    WARN( "%s: %s failed: %s\n", log_name( t ), what, reason );
    if (tls_log) MESSAGE( "wineps4: tls: %s: %s %s failed: %s\n", process_name, log_name( t ), what, reason );
}

/* --- Protocols ---------------------------------------------------------------------------------- */

struct protocol_version
{
    DWORD client, server;
    int version;
    unsigned long no_option;
};

/* (OpenSSL 3.5 here is built without SSL 3) */
static const struct protocol_version tls_versions[] =
{
    { SP_PROT_TLS1_0_CLIENT, SP_PROT_TLS1_0_SERVER, TLS1_VERSION,   SSL_OP_NO_TLSv1 },
    { SP_PROT_TLS1_1_CLIENT, SP_PROT_TLS1_1_SERVER, TLS1_1_VERSION, SSL_OP_NO_TLSv1_1 },
    { SP_PROT_TLS1_2_CLIENT, SP_PROT_TLS1_2_SERVER, TLS1_2_VERSION, SSL_OP_NO_TLSv1_2 },
    { SP_PROT_TLS1_3_CLIENT, SP_PROT_TLS1_3_SERVER, TLS1_3_VERSION, SSL_OP_NO_TLSv1_3 },
};

static const struct protocol_version dtls_versions[] =
{
    { SP_PROT_DTLS1_0_CLIENT, SP_PROT_DTLS1_0_SERVER, DTLS1_VERSION,   0 },
    { SP_PROT_DTLS1_2_CLIENT, SP_PROT_DTLS1_2_SERVER, DTLS1_2_VERSION, 0 },
};

static DWORD supported_protocols;

static NTSTATUS schan_get_enabled_protocols( void *args )
{
    return supported_protocols;
}

/* the oldest and newest of the protocols schannel enabled (OpenSSL's), the ones between not enabled
 * turned off */
static BOOL set_versions( SSL_CTX *ctx, DWORD protocols, BOOL server, BOOL dtls )
{
    const struct protocol_version *versions = dtls ? dtls_versions : tls_versions;
    unsigned int i, count = dtls ? ARRAY_SIZE(dtls_versions) : ARRAY_SIZE(tls_versions);
    int min = 0, max = 0;
    unsigned long no = 0;

    for (i = 0; i < count; i++)
    {
        if (protocols & (server ? versions[i].server : versions[i].client))
        {
            if (!min) min = versions[i].version;
            max = versions[i].version;
        }
        else no |= versions[i].no_option;
    }
    if (!min) return FALSE;
    if (!SSL_CTX_set_min_proto_version( ctx, min ) || !SSL_CTX_set_max_proto_version( ctx, max )) return FALSE;
    if (!dtls) SSL_CTX_set_options( ctx, no );
    return TRUE;
}

/* a server's choice from the client's protocols (ALPN), its own order first (as GnuTLS's
 * GNUTLS_ALPN_SERVER_PRECEDENCE) */
static int alpn_select( SSL *ssl, const unsigned char **out, unsigned char *outlen, const unsigned char *in,
                        unsigned int inlen, void *arg )
{
    struct schan_transport *t = SSL_get_app_data( ssl );
    unsigned char *selected;

    if (!t || !t->alpn) return SSL_TLSEXT_ERR_NOACK;
    if (SSL_select_next_proto( &selected, outlen, t->alpn, t->alpn_len, in, inlen ) != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_NOACK;
    *out = selected;
    return SSL_TLSEXT_ERR_OK;
}

static SSL_CTX *make_ctx( struct ps4_credentials *creds, DWORD protocols, BOOL server, BOOL dtls )
{
    SSL_CTX *ctx = SSL_CTX_new( dtls ? DTLS_method() : TLS_method() );

    if (!ctx) return NULL;
    /* (OpenSSL's workarounds for other implementations' bugs, as Windows' tolerance; no compression) */
    SSL_CTX_set_options( ctx, SSL_OP_ALL | SSL_OP_NO_COMPRESSION | SSL_OP_NO_TICKET );
    if (!set_versions( ctx, protocols, server, dtls ))
    {
        WARN( "no protocol enabled (%#x)\n", (unsigned int)protocols );
        SSL_CTX_free( ctx );
        return NULL;
    }
    /* Windows' choices (AES, no ChaCha20 in TLS 1.2: its cipher has no ALG_ID); security level 1 (OpenSSL
     * 3.5's 2 refuses 1024-bit keys and SHA-1 signatures) */
    SSL_CTX_set_cipher_list( ctx, "DEFAULT:!CHACHA20" );
    SSL_CTX_set_security_level( ctx, 1 );
    /* the chain is checked by crypt32, after the handshake */
    SSL_CTX_set_verify( ctx, SSL_VERIFY_NONE, NULL );
    SSL_CTX_set_session_cache_mode( ctx, SSL_SESS_CACHE_OFF );
    SSL_CTX_set_num_tickets( ctx, 0 );
    SSL_CTX_set_mode( ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER );
    if (server) SSL_CTX_set_alpn_select_cb( ctx, alpn_select, NULL );

    if (creds && creds->cert)
    {
        if (!SSL_CTX_use_certificate( ctx, creds->cert ) || (creds->key && !SSL_CTX_use_PrivateKey( ctx, creds->key )))
        {
            char reason[256];
            ERR_error_string_n( ERR_get_error(), reason, sizeof(reason) );
            ERR_clear_error();
            WARN( "certificate refused: %s\n", reason );
            SSL_CTX_free( ctx );
            return NULL;
        }
    }
    return ctx;
}

/* a context for a session: the credentials' last one when it was made for the same, else a new one
 * (each takes OpenSSL a while); a reference for the caller */
static SSL_CTX *get_ctx( struct ps4_credentials *creds, DWORD protocols, BOOL server, BOOL dtls )
{
    SSL_CTX *ctx;

    if (!creds) return make_ctx( NULL, protocols, server, dtls );
    pthread_mutex_lock( &creds->lock );
    if (creds->ctx && creds->ctx_protocols == protocols && creds->ctx_server == server)
    {
        ctx = creds->ctx;
        SSL_CTX_up_ref( ctx );
    }
    else if ((ctx = make_ctx( creds, protocols, server, dtls )))
    {
        if (creds->ctx) SSL_CTX_free( creds->ctx );
        creds->ctx = ctx;
        creds->ctx_protocols = protocols;
        creds->ctx_server = server;
        SSL_CTX_up_ref( ctx );
    }
    pthread_mutex_unlock( &creds->lock );
    return ctx;
}

/* --- Sessions ----------------------------------------------------------------------------------- */

static NTSTATUS schan_create_session( void *args )
{
    const struct create_session_params *params = args;
    schan_credentials *cred = params->cred;
    BOOL server = cred->credential_use == SECPKG_CRED_INBOUND;
    BOOL dtls = !!(cred->enabled_protocols & SP_PROT_DTLS1_X);
    struct schan_transport *t;
    SSL_CTX *ctx;
    BIO *bio;

    *params->session = 0;

    ERR_clear_error();
    if (!(ctx = get_ctx( creds_from_handle( cred->credentials ), cred->enabled_protocols, server, dtls )))
        return STATUS_INTERNAL_ERROR;
    if (!(t = calloc( 1, sizeof(*t) )))
    {
        SSL_CTX_free( ctx );
        return STATUS_NO_MEMORY;
    }
    t->ssl = SSL_new( ctx );
    SSL_CTX_free( ctx );  /* (the session holds a reference of its own) */
    if (!t->ssl || !(bio = BIO_new( bio_method )))
    {
        if (t->ssl) SSL_free( t->ssl );
        free( t );
        return STATUS_INTERNAL_ERROR;
    }
    BIO_set_data( bio, t );
    SSL_set_bio( t->ssl, bio, bio );  /* (one reference for both) */
    SSL_set_app_data( t->ssl, t );
    t->server = server;
    t->dtls = dtls;
    if (server) SSL_set_accept_state( t->ssl );
    else SSL_set_connect_state( t->ssl );
    init_schan_buffers( &t->in, NULL );
    init_schan_buffers( &t->out, NULL );

    *params->session = (ULONG_PTR)t;
    return STATUS_SUCCESS;
}

static NTSTATUS schan_dispose_session( void *args )
{
    const struct session_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );

    if (!t) return STATUS_SUCCESS;
    SSL_free( t->ssl );  /* (and its BIO) */
    free( t->alpn );
    free( t );
    return STATUS_SUCCESS;
}

/* whether a name is an IP address (a.b.c.d, or IPv6's hexadecimal and colons) */
static BOOL is_address( const char *name )
{
    const char *p;
    BOOL digits_dots = TRUE, hex_colons = strchr( name, ':' ) != NULL;

    for (p = name; *p; p++)
    {
        if (!((*p >= '0' && *p <= '9') || *p == '.')) digits_dots = FALSE;
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F') ||
              *p == ':' || *p == '.' || *p == '[' || *p == ']')) hex_colons = FALSE;
    }
    return digits_dots || hex_colons;
}

/* the server's name for SNI: none for an address (Windows sends none, and servers refuse one) */
static NTSTATUS schan_set_session_target( void *args )
{
    const struct set_session_target_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );

    if (!params->target) return STATUS_SUCCESS;
    snprintf( t->target, sizeof(t->target), "%s", params->target );
    if (!is_address( t->target ) && !SSL_set_tlsext_host_name( t->ssl, t->target ))
    {
        WARN( "SNI %s refused\n", debugstr_a(t->target) );
        ERR_clear_error();
    }
    return STATUS_SUCCESS;
}

/* ApplyControlToken's: close_notify (SCHANNEL_SHUTDOWN); OpenSSL can send no other alert of a caller's */
static NTSTATUS send_alert( struct schan_transport *t, enum control_token token, unsigned int type, unsigned int number )
{
    int ret;

    if (token != CONTROL_TOKEN_SHUTDOWN && !(type == TLS1_ALERT_WARNING && number == TLS1_ALERT_CLOSE_NOTIFY))
    {
        FIXME( "alert %u/%u not sent\n", type, number );
        return SEC_E_OK;
    }
    if (!SSL_is_init_finished( t->ssl )) return SEC_E_OK;
    ret = SSL_shutdown( t->ssl );
    if (ret < 0 && SSL_get_error( t->ssl, ret ) == SSL_ERROR_SSL)
    {
        log_failure( t, "close", SSL_ERROR_SSL );
        return SEC_E_INTERNAL_ERROR;
    }
    return SEC_E_OK;
}

static NTSTATUS schan_handshake( void *args )
{
    const struct handshake_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );
    NTSTATUS status;
    int ret, err;

    init_schan_buffers( &t->in, params->input );
    t->in.limit = params->input_size;
    init_schan_buffers( &t->out, params->output );
    ERR_clear_error();

    if (params->control_token)
    {
        status = send_alert( t, params->control_token, params->alert_type, params->alert_number );
        goto done;
    }

    ret = SSL_do_handshake( t->ssl );
    if (ret == 1)
    {
        TRACE( "Handshake completed\n" );
        log_connection( t );
        status = SEC_E_OK;
    }
    else
    {
        err = SSL_get_error( t->ssl, ret );
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
        {
            TRACE( "Continue...\n" );
            status = SEC_I_CONTINUE_NEEDED;
        }
        else
        {
            log_failure( t, "handshake", err );
            status = SEC_E_INTERNAL_ERROR;
        }
    }

done:
    *params->input_offset = t->in.offset;
    *params->output_buffer_idx = t->out.current_buffer_idx;
    *params->output_offset = t->out.offset;
    init_schan_buffers( &t->in, NULL );  /* (the caller's buffers are gone after this) */
    init_schan_buffers( &t->out, NULL );
    return status;
}

/* --- What schannel.c asks about a session ------------------------------------------------------ */

static int cipher_nid( const struct schan_transport *t )
{
    const SSL_CIPHER *cipher = SSL_get_current_cipher( t->ssl );
    return cipher ? SSL_CIPHER_get_cipher_nid( cipher ) : NID_undef;
}

static BOOL cipher_is_aead( int nid )
{
    switch (nid)
    {
    case NID_aes_128_gcm: case NID_aes_256_gcm:
    case NID_aes_128_ccm: case NID_aes_256_ccm:
    case NID_chacha20_poly1305:
        return TRUE;
    default:
        return FALSE;
    }
}

/* the MAC's digest; for an AEAD cipher the handshake's (as GnuTLS's: the PRF's, RFC 5289) */
static const EVP_MD *mac_digest( const struct schan_transport *t, BOOL *aead )
{
    const SSL_CIPHER *cipher = SSL_get_current_cipher( t->ssl );
    int nid;

    *aead = FALSE;
    if (!cipher) return NULL;
    if (cipher_is_aead( SSL_CIPHER_get_cipher_nid( cipher ) ))
    {
        *aead = TRUE;
        return SSL_CIPHER_get_handshake_digest( cipher );
    }
    nid = SSL_CIPHER_get_digest_nid( cipher );
    return nid == NID_undef ? NULL : EVP_get_digestbynid( nid );
}

static DWORD protocol_flag( const struct schan_transport *t )
{
    const struct protocol_version *versions = t->dtls ? dtls_versions : tls_versions;
    unsigned int i, count = t->dtls ? ARRAY_SIZE(dtls_versions) : ARRAY_SIZE(tls_versions);
    int version = SSL_version( t->ssl );

    for (i = 0; i < count; i++)
        if (versions[i].version == version) return t->server ? versions[i].server : versions[i].client;
    FIXME( "unknown protocol %#x\n", version );
    return 0;
}

static ALG_ID get_cipher_algid( int nid )
{
    switch (nid)
    {
    case NID_undef: return 0;
    case NID_rc4: return CALG_RC4;
    case NID_des_cbc: return CALG_DES;
    case NID_des_ede3_cbc: return CALG_3DES;
    case NID_aes_128_cbc: case NID_aes_128_gcm: case NID_aes_128_ccm: return CALG_AES_128;
    case NID_aes_256_cbc: case NID_aes_256_gcm: case NID_aes_256_ccm: return CALG_AES_256;
    default:
        FIXME( "unknown cipher %d\n", nid );
        return 0;
    }
}

static ALG_ID get_hash_algid( const EVP_MD *md )
{
    if (!md) return 0;
    switch (EVP_MD_get_type( md ))
    {
    case NID_md5: return CALG_MD5;
    case NID_sha1: return CALG_SHA1;
    case NID_sha256: return CALG_SHA_256;
    case NID_sha384: return CALG_SHA_384;
    case NID_sha512: return CALG_SHA_512;
    default:
        FIXME( "unknown digest %d\n", EVP_MD_get_type( md ) );
        return 0;
    }
}

static ALG_ID get_kx_algid( const struct schan_transport *t )
{
    const SSL_CIPHER *cipher = SSL_get_current_cipher( t->ssl );

    if (!cipher) return 0;
    switch (SSL_CIPHER_get_kx_nid( cipher ))
    {
    case NID_kx_rsa: return CALG_RSA_KEYX;
    case NID_kx_dhe: return CALG_DH_EPHEM;
    case NID_kx_ecdhe: case NID_kx_any: return CALG_ECDH_EPHEM;  /* (TLS 1.3's: (EC)DHE) */
    default:
        FIXME( "unknown key exchange %d\n", SSL_CIPHER_get_kx_nid( cipher ) );
        return 0;
    }
}

/* the server's certificate's key: CALG_RSA_SIGN, CALG_ECDSA or 0 */
static ALG_ID get_signature_algid( const struct schan_transport *t )
{
    const SSL_CIPHER *cipher = SSL_get_current_cipher( t->ssl );
    X509 *cert;
    EVP_PKEY *key;

    if (!cipher) return 0;
    switch (SSL_CIPHER_get_auth_nid( cipher ))
    {
    case NID_auth_rsa: return CALG_RSA_SIGN;
    case NID_auth_ecdsa: return CALG_ECDSA;
    case NID_auth_any:  /* (TLS 1.3: the certificate's) */
        cert = t->server ? SSL_get_certificate( t->ssl ) : SSL_get0_peer_certificate( t->ssl );
        if (!cert || !(key = X509_get0_pubkey( cert ))) return 0;
        if (EVP_PKEY_is_a( key, "RSA" ) || EVP_PKEY_is_a( key, "RSA-PSS" )) return CALG_RSA_SIGN;
        if (EVP_PKEY_is_a( key, "EC" )) return CALG_ECDSA;
        return 0;
    default:
        return 0;
    }
}

static unsigned int cipher_block_size( const struct schan_transport *t )
{
    int nid = cipher_nid( t );
    const EVP_CIPHER *cipher;

    if (nid == NID_undef) return 0;
    if (cipher_is_aead( nid ) && nid != NID_chacha20_poly1305) return 16;  /* (AES's) */
    if (!(cipher = EVP_get_cipherbynid( nid ))) return 1;
    return EVP_CIPHER_get_block_size( cipher );
}

static NTSTATUS schan_get_session_cipher_block_size( void *args )
{
    const struct session_params *params = args;
    return cipher_block_size( transport_from_handle( params->session ) );
}

static NTSTATUS schan_get_max_message_size( void *args )
{
    return SSL3_RT_MAX_PLAIN_LENGTH;  /* (16384, as GnuTLS's gnutls_record_get_max_size) */
}

static NTSTATUS schan_get_connection_info( void *args )
{
    const struct get_connection_info_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );
    SecPkgContext_ConnectionInfo *info = params->info;
    const SSL_CIPHER *cipher = SSL_get_current_cipher( t->ssl );
    const EVP_MD *md;
    BOOL aead;

    md = mac_digest( t, &aead );
    info->dwProtocol = protocol_flag( t );
    info->aiCipher = get_cipher_algid( cipher_nid( t ) );
    info->dwCipherStrength = cipher ? SSL_CIPHER_get_bits( cipher, NULL ) : 0;
    info->aiHash = get_hash_algid( md );
    /* (the MAC key's bits, none with AEAD, as GnuTLS's: schannel.c's stream trailer is this + 256) */
    info->dwHashStrength = (md && !aead) ? EVP_MD_get_size( md ) * 8 : 0;
    info->aiExch = get_kx_algid( t );
    /* FIXME: info->dwExchStrength? */
    info->dwExchStrength = 0;
    return SEC_E_OK;
}

static DWORD get_protocol_version( const struct schan_transport *t )
{
    switch (SSL_version( t->ssl ))
    {
    case TLS1_VERSION:    return 0x301;
    case TLS1_1_VERSION:  return 0x302;
    case TLS1_2_VERSION:  return 0x303;
    case TLS1_3_VERSION:  return 0x304;
    case DTLS1_VERSION:   return 0x201;
    case DTLS1_2_VERSION: return 0x202;
    default:
        FIXME( "unknown protocol %#x\n", SSL_version( t->ssl ) );
        return 0;
    }
}

static void copy_ascii( WCHAR *dst, const char *src )
{
    while ((*dst++ = (unsigned char)*src++));
}

static void append_ascii( WCHAR *dst, const char *src )
{
    while (*dst) dst++;
    copy_ascii( dst, src );
}

static const char *cipher_str( int nid )
{
    switch (nid)
    {
    case NID_aes_128_cbc: case NID_aes_256_cbc:
    case NID_aes_128_gcm: case NID_aes_256_gcm:
    case NID_aes_128_ccm: case NID_aes_256_ccm:
        return "AES";
    case NID_des_ede3_cbc: return "3DES";
    case NID_rc4: return "RC4";
    case NID_chacha20_poly1305: return "CHACHA20";
    default:
        FIXME( "unknown cipher %d\n", nid );
        return "<unknown>";
    }
}

static const char *chaining_mode_str( int nid )
{
    switch (nid)
    {
    case NID_aes_128_cbc: case NID_aes_256_cbc: case NID_des_ede3_cbc: return "CBC";
    case NID_aes_128_gcm: case NID_aes_256_gcm: return "GCM";
    case NID_aes_128_ccm: case NID_aes_256_ccm: return "CCM";
    default:
        FIXME( "unknown cipher %d\n", nid );
        return "<unknown>";
    }
}

static const char *hash_str( const struct schan_transport *t, BOOL full )
{
    BOOL aead;
    const EVP_MD *md = mac_digest( t, &aead );

    if (aead) return "";
    switch (md ? EVP_MD_get_type( md ) : NID_undef)
    {
    case NID_sha1: return full ? "SHA1" : "SHA";
    case NID_sha224: return "SHA224";
    case NID_sha256: return "SHA256";
    case NID_sha384: return "SHA384";
    case NID_sha512: return "SHA512";
    default:
        FIXME( "unknown mac\n" );
        return "<unknown>";
    }
}

static const char *exchange_str( const struct schan_transport *t, BOOL full )
{
    const SSL_CIPHER *cipher = SSL_get_current_cipher( t->ssl );

    switch (cipher ? SSL_CIPHER_get_kx_nid( cipher ) : NID_undef)
    {
    case NID_kx_ecdhe: case NID_kx_any: return full ? "ECDHE" : "ECDH";
    case NID_kx_dhe: return full ? "DHE" : "DH";
    case NID_kx_rsa: return "RSA";
    default:
        FIXME( "unknown kx\n" );
        return "<unknown>";
    }
}

static const char *certificate_str( const struct schan_transport *t )
{
    switch (get_signature_algid( t ))
    {
    case CALG_RSA_SIGN: return "RSA";
    case CALG_ECDSA: return "ECDSA";
    default:
        FIXME( "unknown certificate key\n" );
        return "<unknown>";
    }
}

static NTSTATUS schan_get_cipher_info( void *args )
{
    const struct get_cipher_info_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );
    SecPkgContext_CipherInfo *info = params->info;
    const SSL_CIPHER *cipher = SSL_get_current_cipher( t->ssl );
    int nid = cipher_nid( t );
    char buf[16];
    BOOL aead;
    const EVP_MD *md = mac_digest( t, &aead );

    info->dwProtocol = get_protocol_version( t );
    info->dwCipherSuite = cipher ? SSL_CIPHER_get_protocol_id( cipher ) : 0;
    info->dwBaseCipherSuite = info->dwCipherSuite;
    copy_ascii( info->szCipher, cipher_str( nid ) );
    info->dwCipherLen = cipher ? SSL_CIPHER_get_bits( cipher, NULL ) : 0;
    info->dwCipherBlockLen = cipher_block_size( t );
    copy_ascii( info->szHash, hash_str( t, TRUE ) );
    info->dwHashLen = (md && !aead) ? EVP_MD_get_size( md ) * 8 : 0;
    copy_ascii( info->szExchange, exchange_str( t, FALSE ) );
    info->dwMinExchangeLen = 0;
    info->dwMaxExchangeLen = 65536;
    copy_ascii( info->szCertificate, certificate_str( t ) );
    info->dwKeyType = 0; /* FIXME */

    /* TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, as GnuTLS's */
    copy_ascii( info->szCipherSuite, "TLS_" );
    append_ascii( info->szCipherSuite, exchange_str( t, TRUE ) );
    append_ascii( info->szCipherSuite, "_" );
    append_ascii( info->szCipherSuite, certificate_str( t ) );
    append_ascii( info->szCipherSuite, "_WITH_" );
    append_ascii( info->szCipherSuite, cipher_str( nid ) );
    snprintf( buf, sizeof(buf), "_%u_", (unsigned int)info->dwCipherLen );
    append_ascii( info->szCipherSuite, buf );
    append_ascii( info->szCipherSuite, chaining_mode_str( nid ) );
    append_ascii( info->szCipherSuite, "_" );
    if (aead) append_ascii( info->szCipherSuite, md && EVP_MD_get_type( md ) == NID_sha384 ? "SHA384" : "SHA256" );
    else append_ascii( info->szCipherSuite, hash_str( t, FALSE ) );
    return SEC_E_OK;
}

/* tls-unique: the first Finished message of the last handshake (the client's; a resumed session's, the
 * server's) */
static NTSTATUS schan_get_unique_channel_binding( void *args )
{
    const struct get_unique_channel_binding_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );
    unsigned char finished[EVP_MAX_MD_SIZE];
    BOOL own = (!SSL_session_reused( t->ssl )) == !t->server;
    size_t size;
    SECURITY_STATUS ret;

    size = own ? SSL_get_finished( t->ssl, finished, sizeof(finished) )
               : SSL_get_peer_finished( t->ssl, finished, sizeof(finished) );
    if (!size || size > sizeof(finished)) return SEC_E_INTERNAL_ERROR;
    if (params->buffer && *params->bufsize >= size)
    {
        memcpy( params->buffer, finished, size );
        ret = SEC_E_OK;
    }
    else ret = SEC_E_BUFFER_TOO_SMALL;

    *params->bufsize = size;
    return ret;
}

static NTSTATUS schan_get_key_signature_algorithm( void *args )
{
    const struct session_params *params = args;
    return get_signature_algid( transport_from_handle( params->session ) );
}

/* the peer's certificate and the chain it sent (sizes, then the DER certificates one after another) */
static NTSTATUS schan_get_session_peer_certificate( void *args )
{
    const struct get_session_peer_certificate_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );
    X509 *leaf = SSL_get0_peer_certificate( t->ssl );
    STACK_OF(X509) *chain = SSL_get_peer_cert_chain( t->ssl );
    X509 *certs[16];
    unsigned int i, count = 0, size;
    int len;
    unsigned char *ptr;
    ULONG *sizes;

    if (!leaf) return SEC_E_INTERNAL_ERROR;
    certs[count++] = leaf;
    /* (a client's chain starts with the server's certificate, a server's doesn't) */
    for (i = 0; chain && i < (unsigned int)sk_X509_num( chain ) && count < ARRAY_SIZE(certs); i++)
    {
        X509 *cert = sk_X509_value( chain, i );
        if (X509_cmp( cert, leaf )) certs[count++] = cert;
    }

    size = count * sizeof(*sizes);
    for (i = 0; i < count; i++)
    {
        if ((len = i2d_X509( certs[i], NULL )) <= 0) return SEC_E_INTERNAL_ERROR;
        size += len;
    }

    if (!params->buffer || *params->bufsize < size)
    {
        *params->bufsize = size;
        return SEC_E_BUFFER_TOO_SMALL;
    }
    sizes = (ULONG *)params->buffer;
    ptr = params->buffer + count * sizeof(*sizes);
    for (i = 0; i < count; i++) sizes[i] = i2d_X509( certs[i], &ptr );  /* (moves ptr on) */

    *params->bufsize = size;
    *params->retcount = count;
    return SEC_E_OK;
}

/* --- Data --------------------------------------------------------------------------------------- */

static NTSTATUS schan_send( void *args )
{
    const struct send_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );
    size_t total = 0, written;
    int ret, err;

    init_schan_buffers( &t->in, NULL );
    init_schan_buffers( &t->out, params->output );
    ERR_clear_error();

    while (total < params->length)
    {
        written = 0;
        ret = SSL_write_ex( t->ssl, (const char *)params->buffer + total, params->length - total, &written );
        if (ret)
        {
            total += written;
            TRACE( "sent %lu now %lu/%u\n", (unsigned long)written, (unsigned long)total, (unsigned)params->length );
            continue;
        }
        err = SSL_get_error( t->ssl, ret );
        if (err == SSL_ERROR_WANT_WRITE)
        {
            SIZE_T count = 0;

            if (get_buffer( &t->out, &count )) continue;
            init_schan_buffers( &t->out, NULL );
            return SEC_I_CONTINUE_NEEDED;
        }
        log_failure( t, "send", err );
        init_schan_buffers( &t->out, NULL );
        return SEC_E_INTERNAL_ERROR;
    }

    *params->output_buffer_idx = t->out.current_buffer_idx;
    *params->output_offset = t->out.offset;
    init_schan_buffers( &t->out, NULL );
    return SEC_E_OK;
}

static NTSTATUS schan_recv( void *args )
{
    const struct recv_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );
    size_t data_size = *params->length;
    size_t received = 0, got;
    SECURITY_STATUS status = SEC_E_OK;
    int ret, err;

    init_schan_buffers( &t->in, params->input );
    t->in.limit = params->input_size;
    init_schan_buffers( &t->out, NULL );
    ERR_clear_error();

    while (received < data_size)
    {
        got = 0;
        ret = SSL_read_ex( t->ssl, (char *)params->buffer + received, data_size - received, &got );
        if (ret)
        {
            received += got;
            continue;
        }
        err = SSL_get_error( t->ssl, ret );
        if (err == SSL_ERROR_WANT_READ)
        {
            SIZE_T count = 0;

            if (!get_buffer( &t->in, &count )) break;
        }
        else if (err == SSL_ERROR_ZERO_RETURN)  /* (close_notify) */
            break;
        else if (err == SSL_ERROR_WANT_WRITE)  /* (the server asked for a new handshake) */
        {
            TRACE( "Rehandshake requested\n" );
            status = SEC_I_RENEGOTIATE;
            break;
        }
        else
        {
            log_failure( t, "receive", err );
            init_schan_buffers( &t->in, NULL );
            return SEC_E_INTERNAL_ERROR;
        }
    }

    *params->length = received;
    init_schan_buffers( &t->in, NULL );
    return status;
}

/* --- ALPN, DTLS --------------------------------------------------------------------------------- */

static NTSTATUS schan_set_application_protocols( void *args )
{
    const struct set_application_protocols_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );
    unsigned int extension, offset = 0, i;
    unsigned short list_len;
    const unsigned char *list;

    if (sizeof(unsigned int) > params->buflen) return STATUS_INVALID_PARAMETER;
    offset += sizeof(unsigned int);  /* (the extension's length) */

    if (offset + sizeof(extension) > params->buflen) return STATUS_INVALID_PARAMETER;
    extension = *(unsigned int *)&params->buffer[offset];
    if (extension != SecApplicationProtocolNegotiationExt_ALPN)
    {
        FIXME("extension %u not supported\n", extension);
        return STATUS_NOT_SUPPORTED;
    }
    offset += sizeof(extension);

    if (offset + sizeof(list_len) > params->buflen) return STATUS_INVALID_PARAMETER;
    list_len = *(unsigned short *)&params->buffer[offset];
    offset += sizeof(list_len);

    if (offset + list_len > params->buflen || !list_len) return STATUS_INVALID_PARAMETER;
    /* (the list is TLS's own format already: each name after its length) */
    list = &params->buffer[offset];
    for (i = 0; i < list_len; i += 1 + list[i])
        if (!list[i] || i + 1 + list[i] > list_len) return STATUS_INVALID_PARAMETER;

    free( t->alpn );
    t->alpn_len = 0;
    if (!(t->alpn = malloc( list_len ))) return STATUS_NO_MEMORY;
    memcpy( t->alpn, list, list_len );
    t->alpn_len = list_len;
    if (!t->server && SSL_set_alpn_protos( t->ssl, t->alpn, t->alpn_len ))
        WARN( "ALPN refused\n" );
    return STATUS_SUCCESS;
}

static NTSTATUS schan_get_application_protocol( void *args )
{
    const struct get_application_protocol_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );
    SecPkgContext_ApplicationProtocol *protocol = params->protocol;
    const unsigned char *selected = NULL;
    unsigned int size = 0;

    memset(protocol, 0, sizeof(*protocol));
    SSL_get0_alpn_selected( t->ssl, &selected, &size );
    if (!selected || !size) return SEC_E_OK;

    if (size <= sizeof(protocol->ProtocolId))
    {
        protocol->ProtoNegoStatus = SecApplicationProtocolNegotiationStatus_Success;
        protocol->ProtoNegoExt    = SecApplicationProtocolNegotiationExt_ALPN;
        protocol->ProtocolIdSize  = size;
        memcpy(protocol->ProtocolId, selected, size);
        TRACE("returning %s\n", wine_dbgstr_an((const char *)selected, size));
    }
    return SEC_E_OK;
}

static NTSTATUS schan_set_dtls_mtu( void *args )
{
    const struct set_dtls_mtu_params *params = args;
    struct schan_transport *t = transport_from_handle( params->session );

    t->mtu = params->mtu;
    if (t->dtls) SSL_set_mtu( t->ssl, params->mtu );
    TRACE("MTU set to %u\n", params->mtu);
    return SEC_E_OK;
}

static NTSTATUS schan_set_dtls_timeouts( void *args )
{
    const struct set_dtls_timeouts_params *params = args;

    /* (no timer here: OpenSSL resends nothing by itself on this BIO) */
    TRACE( "timeouts %u %u ms not used\n", params->retrans_timeout, params->total_timeout );
    return SEC_E_OK;
}

/* --- Credentials -------------------------------------------------------------------------------- */

/* a PRIVATEKEYBLOB's RSA key (little-endian numbers after the header) */
static EVP_PKEY *get_key( ULONG key_size, const BYTE *key_blob )
{
    const RSAPUBKEY *rsakey;
    const BYTE *ptr;
    ULONG bytes, half;
    BIGNUM *bn[8] = { NULL };
    static const char * const names[8] =
    {
        OSSL_PKEY_PARAM_RSA_N, OSSL_PKEY_PARAM_RSA_E, OSSL_PKEY_PARAM_RSA_FACTOR1, OSSL_PKEY_PARAM_RSA_FACTOR2,
        OSSL_PKEY_PARAM_RSA_EXPONENT1, OSSL_PKEY_PARAM_RSA_EXPONENT2, OSSL_PKEY_PARAM_RSA_COEFFICIENT1,
        OSSL_PKEY_PARAM_RSA_D,
    };
    OSSL_PARAM_BLD *bld = NULL;
    OSSL_PARAM *params = NULL;
    EVP_PKEY_CTX *ctx = NULL;
    EVP_PKEY *key = NULL;
    unsigned int i;

    if (!key_blob || key_size < sizeof(BLOBHEADER) + sizeof(RSAPUBKEY)) return NULL;
    rsakey = (const RSAPUBKEY *)(key_blob + sizeof(BLOBHEADER));
    TRACE("RSA key bitlen %u pubexp %u\n", (unsigned)rsakey->bitlen, (unsigned)rsakey->pubexp);
    if (rsakey->magic != 0x32415352 /* RSA2 */)
    {
        FIXME( "key magic %#x not supported\n", (unsigned int)rsakey->magic );
        return NULL;
    }
    bytes = rsakey->bitlen / 8;
    half = rsakey->bitlen / 16;
    if (key_size < sizeof(BLOBHEADER) + sizeof(RSAPUBKEY) + bytes * 2 + half * 5) return NULL;

    ptr = (const BYTE *)(rsakey + 1);
    bn[0] = BN_lebin2bn( ptr, bytes, NULL ); ptr += bytes;  /* modulus */
    if ((bn[1] = BN_new())) BN_set_word( bn[1], rsakey->pubexp );
    for (i = 2; i < 7; i++) { bn[i] = BN_lebin2bn( ptr, half, NULL ); ptr += half; }  /* p, q, dp, dq, qinv */
    bn[7] = BN_lebin2bn( ptr, bytes, NULL );  /* private exponent */

    if (!(bld = OSSL_PARAM_BLD_new())) goto done;
    for (i = 0; i < ARRAY_SIZE(bn); i++)
        if (!bn[i] || !OSSL_PARAM_BLD_push_BN( bld, names[i], bn[i] )) goto done;
    if (!(params = OSSL_PARAM_BLD_to_param( bld ))) goto done;
    if (!(ctx = EVP_PKEY_CTX_new_from_name( NULL, "RSA", NULL ))) goto done;
    if (EVP_PKEY_fromdata_init( ctx ) <= 0 || EVP_PKEY_fromdata( ctx, &key, EVP_PKEY_KEYPAIR, params ) <= 0) key = NULL;

done:
    EVP_PKEY_CTX_free( ctx );
    OSSL_PARAM_free( params );
    OSSL_PARAM_BLD_free( bld );
    for (i = 0; i < ARRAY_SIZE(bn); i++) BN_clear_free( bn[i] );
    if (!key) WARN( "key not imported\n" );
    return key;
}

static NTSTATUS schan_allocate_certificate_credentials( void *args )
{
    const struct allocate_certificate_credentials_params *params = args;
    struct ps4_credentials *creds;

    if (!(creds = calloc( 1, sizeof(*creds) ))) return STATUS_NO_MEMORY;
    pthread_mutex_init( &creds->lock, NULL );

    if (params->cert_blob)
    {
        const unsigned char *ptr = params->cert_blob;

        if (params->cert_encoding != X509_ASN_ENCODING)
        {
            FIXME("encoding type %u not supported\n", (unsigned)params->cert_encoding);
            goto fail;
        }
        if (!(creds->cert = d2i_X509( NULL, &ptr, params->cert_size )))
        {
            WARN( "certificate not read\n" );
            goto fail;
        }
        if (!(creds->key = get_key( params->key_size, params->key_blob ))) goto fail;
    }

    params->c->credentials = (ULONG_PTR)creds;
    return STATUS_SUCCESS;

fail:
    ERR_clear_error();
    X509_free( creds->cert );
    pthread_mutex_destroy( &creds->lock );
    free( creds );
    return STATUS_INTERNAL_ERROR;
}

static NTSTATUS schan_free_certificate_credentials( void *args )
{
    const struct free_certificate_credentials_params *params = args;
    struct ps4_credentials *creds = creds_from_handle( params->c->credentials );

    if (!creds) return STATUS_SUCCESS;
    if (creds->ctx) SSL_CTX_free( creds->ctx );
    X509_free( creds->cert );
    EVP_PKEY_free( creds->key );
    pthread_mutex_destroy( &creds->lock );
    free( creds );
    return STATUS_SUCCESS;
}

/* --- Start --------------------------------------------------------------------------------------- */

/* the program's file name, for the log */
static void get_process_name( void )
{
    ULONG_PTR buffer[(sizeof(UNICODE_STRING) + MAX_PATH * 2 * sizeof(WCHAR)) / sizeof(ULONG_PTR)];
    UNICODE_STRING *name = (UNICODE_STRING *)buffer;
    ULONG len = 0, i, start = 0, n = 0;

    strcpy( process_name, "?" );
    if (NtQueryInformationProcess( NtCurrentProcess(), ProcessImageFileName, buffer, sizeof(buffer), &len ) ||
        !name->Buffer)
        return;
    len = name->Length / sizeof(WCHAR);
    for (i = 0; i < len; i++) if (name->Buffer[i] == '\\' || name->Buffer[i] == '/') start = i + 1;
    for (i = start; i < len && n < sizeof(process_name) - 1; i++)
        process_name[n++] = name->Buffer[i] < 0x80 ? name->Buffer[i] : '?';
    process_name[n] = 0;
}

static NTSTATUS process_attach( void *args )
{
    const char *setting = getenv( "WINEPS4_TLS_LOG" );
    unsigned int i;

    tls_log = !setting || strcmp( setting, "0" );
    get_process_name();

    if (!OPENSSL_init_ssl( OPENSSL_INIT_NO_LOAD_CONFIG | OPENSSL_INIT_NO_ATEXIT, NULL ))
    {
        ERR( "OpenSSL not started\n" );
        return STATUS_DLL_NOT_FOUND;
    }
    if (!RAND_set_rand_method( &ps4_rand_method )) WARN( "random numbers stay OpenSSL's\n" );

    if (!bio_method)
    {
        BIO_METHOD *method = BIO_meth_new( BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "schannel" );

        if (!method || !BIO_meth_set_read( method, bio_read ) || !BIO_meth_set_write( method, bio_write ) ||
            !BIO_meth_set_puts( method, bio_puts ) || !BIO_meth_set_ctrl( method, bio_ctrl ) ||
            !BIO_meth_set_create( method, bio_create ) || !BIO_meth_set_destroy( method, bio_destroy ))
        {
            ERR( "no BIO method\n" );
            BIO_meth_free( method );
            return STATUS_DLL_NOT_FOUND;
        }
        bio_method = method;
    }

    supported_protocols = 0;
    for (i = 0; i < ARRAY_SIZE(tls_versions); i++)
        supported_protocols |= tls_versions[i].client | tls_versions[i].server;
    for (i = 0; i < ARRAY_SIZE(dtls_versions); i++)
        supported_protocols |= dtls_versions[i].client | dtls_versions[i].server;
    TRACE( "%s, protocols %#x\n", OpenSSL_version( OPENSSL_VERSION ), (unsigned int)supported_protocols );
    return STATUS_SUCCESS;
}

static NTSTATUS process_detach( void *args )
{
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    process_attach,
    process_detach,
    schan_allocate_certificate_credentials,
    schan_create_session,
    schan_dispose_session,
    schan_free_certificate_credentials,
    schan_get_application_protocol,
    schan_get_cipher_info,
    schan_get_connection_info,
    schan_get_enabled_protocols,
    schan_get_key_signature_algorithm,
    schan_get_max_message_size,
    schan_get_session_cipher_block_size,
    schan_get_session_peer_certificate,
    schan_get_unique_channel_binding,
    schan_handshake,
    schan_recv,
    schan_send,
    schan_set_application_protocols,
    schan_set_dtls_mtu,
    schan_set_session_target,
    schan_set_dtls_timeouts,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count);

#ifdef _WIN64

/* --- 32-bit programs' calls (WoW64), as schannel_gnutls.c's ------------------------------------- */

typedef ULONG PTR32;

typedef struct SecBufferDesc32
{
    ULONG ulVersion;
    ULONG cBuffers;
    PTR32 pBuffers;
} SecBufferDesc32;

typedef struct SecBuffer32
{
    ULONG cbBuffer;
    ULONG BufferType;
    PTR32 pvBuffer;
} SecBuffer32;

static NTSTATUS wow64_schan_allocate_certificate_credentials( void *args )
{
    struct
    {
        PTR32 c;
        ULONG cert_encoding;
        ULONG cert_size;
        PTR32 cert_blob;
        ULONG key_size;
        PTR32 key_blob;
    } const *params32 = args;
    struct allocate_certificate_credentials_params params =
    {
        ULongToPtr(params32->c),
        params32->cert_encoding,
        params32->cert_size,
        ULongToPtr(params32->cert_blob),
        params32->key_size,
        ULongToPtr(params32->key_blob),
    };
    return schan_allocate_certificate_credentials(&params);
}

static NTSTATUS wow64_schan_create_session( void *args )
{
    struct
    {
        PTR32 cred;
        PTR32 session;
    } const *params32 = args;
    struct create_session_params params =
    {
        ULongToPtr(params32->cred),
        ULongToPtr(params32->session),
    };
    return schan_create_session(&params);
}

static NTSTATUS wow64_schan_free_certificate_credentials( void *args )
{
    struct
    {
        PTR32 c;
    } const *params32 = args;
    struct free_certificate_credentials_params params =
    {
        ULongToPtr(params32->c),
    };
    return schan_free_certificate_credentials(&params);
}

static NTSTATUS wow64_schan_get_application_protocol( void *args )
{
    struct
    {
        schan_session session;
        PTR32 protocol;
    } const *params32 = args;
    struct get_application_protocol_params params =
    {
        params32->session,
        ULongToPtr(params32->protocol),
    };
    return schan_get_application_protocol(&params);
}

static NTSTATUS wow64_schan_get_connection_info( void *args )
{
    struct
    {
        schan_session session;
        PTR32 info;
    } const *params32 = args;
    struct get_connection_info_params params =
    {
        params32->session,
        ULongToPtr(params32->info),
    };
    return schan_get_connection_info(&params);
}

static NTSTATUS wow64_schan_get_cipher_info( void *args )
{
    struct
    {
        schan_session session;
        PTR32 info;
    } const *params32 = args;
    struct get_cipher_info_params params =
    {
        params32->session,
        ULongToPtr(params32->info),
    };
    return schan_get_cipher_info(&params);
}

static NTSTATUS wow64_schan_get_session_peer_certificate( void *args )
{
    struct
    {
        schan_session session;
        PTR32 buffer;
        PTR32 bufsize;
        PTR32 retcount;
    } const *params32 = args;
    struct get_session_peer_certificate_params params =
    {
        params32->session,
        ULongToPtr(params32->buffer),
        ULongToPtr(params32->bufsize),
        ULongToPtr(params32->retcount),
    };
    return schan_get_session_peer_certificate(&params);
}

static NTSTATUS wow64_schan_get_unique_channel_binding( void *args )
{
    struct
    {
        schan_session session;
        PTR32 buffer;
        PTR32 bufsize;
    } const *params32 = args;
    struct get_unique_channel_binding_params params =
    {
        params32->session,
        ULongToPtr(params32->buffer),
        ULongToPtr(params32->bufsize),
    };
    return schan_get_unique_channel_binding(&params);
}

static void secbufferdesc_32to64(const SecBufferDesc32 *desc32, SecBufferDesc *desc)
{
    unsigned int i;

    desc->ulVersion = desc32->ulVersion;
    desc->cBuffers = desc32->cBuffers;
    for (i = 0; i < desc->cBuffers; ++i)
    {
        SecBuffer32 *buffer32 = ULongToPtr(desc32->pBuffers + i * sizeof(*buffer32));
        desc->pBuffers[i].cbBuffer = buffer32->cbBuffer;
        desc->pBuffers[i].BufferType = buffer32->BufferType;
        desc->pBuffers[i].pvBuffer = ULongToPtr(buffer32->pvBuffer);
    }
}

static NTSTATUS wow64_schan_handshake( void *args )
{
    SecBuffer input_buffers[3];
    SecBufferDesc input = { 0, 0, input_buffers };
    SecBuffer output_buffers[3];
    SecBufferDesc output = { 0, 0, output_buffers };

    struct
    {
        schan_session session;
        PTR32 input;
        ULONG input_size;
        PTR32 output;
        PTR32 input_offset;
        PTR32 output_buffer_idx;
        PTR32 output_offset;
        enum control_token control_token;
        unsigned int alert_type;
        unsigned int alert_number;
    } const *params32 = args;
    struct handshake_params params =
    {
        params32->session,
        params32->input ? &input : NULL,
        params32->input_size,
        params32->output ? &output : NULL,
        ULongToPtr(params32->input_offset),
        ULongToPtr(params32->output_buffer_idx),
        ULongToPtr(params32->output_offset),
        params32->control_token,
        params32->alert_type,
        params32->alert_number,
    };
    if (params32->input)
    {
        SecBufferDesc32 *desc32 = ULongToPtr(params32->input);
        assert(desc32->cBuffers <= ARRAY_SIZE(input_buffers));
        secbufferdesc_32to64(desc32, &input);
    }
    if (params32->output)
    {
        SecBufferDesc32 *desc32 = ULongToPtr(params32->output);
        assert(desc32->cBuffers <= ARRAY_SIZE(output_buffers));
        secbufferdesc_32to64(desc32, &output);
    }
    return schan_handshake(&params);
}

static NTSTATUS wow64_schan_recv( void *args )
{
    SecBuffer buffers[3];
    SecBufferDesc input = { 0, 0, buffers };

    struct
    {
        schan_session session;
        PTR32 input;
        ULONG input_size;
        PTR32 buffer;
        PTR32 length;
    } const *params32 = args;
    struct recv_params params =
    {
        params32->session,
        params32->input ? &input : NULL,
        params32->input_size,
        ULongToPtr(params32->buffer),
        ULongToPtr(params32->length),
    };
    if (params32->input)
    {
        SecBufferDesc32 *desc32 = ULongToPtr(params32->input);
        assert(desc32->cBuffers <= ARRAY_SIZE(buffers));
        secbufferdesc_32to64(desc32, &input);
    }
    return schan_recv(&params);
}

static NTSTATUS wow64_schan_send( void *args )
{
    SecBuffer buffers[3];
    SecBufferDesc output = { 0, 0, buffers };

    struct
    {
        schan_session session;
        PTR32 output;
        PTR32 buffer;
        ULONG length;
        PTR32 output_buffer_idx;
        PTR32 output_offset;
    } const *params32 = args;
    struct send_params params =
    {
        params32->session,
        params32->output ? &output : NULL,
        ULongToPtr(params32->buffer),
        params32->length,
        ULongToPtr(params32->output_buffer_idx),
        ULongToPtr(params32->output_offset),
    };
    if (params32->output)
    {
        SecBufferDesc32 *desc32 = ULongToPtr(params32->output);
        assert(desc32->cBuffers <= ARRAY_SIZE(buffers));
        secbufferdesc_32to64(desc32, &output);
    }
    return schan_send(&params);
}

static NTSTATUS wow64_schan_set_application_protocols( void *args )
{
    struct
    {
        schan_session session;
        PTR32 buffer;
        unsigned int buflen;
    } const *params32 = args;
    struct set_application_protocols_params params =
    {
        params32->session,
        ULongToPtr(params32->buffer),
        params32->buflen,
    };
    return schan_set_application_protocols(&params);
}

static NTSTATUS wow64_schan_set_session_target( void *args )
{
    struct
    {
        schan_session session;
        PTR32 target;
    } const *params32 = args;
    struct set_session_target_params params =
    {
        params32->session,
        ULongToPtr(params32->target),
    };
    return schan_set_session_target(&params);
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    process_attach,
    process_detach,
    wow64_schan_allocate_certificate_credentials,
    wow64_schan_create_session,
    schan_dispose_session,
    wow64_schan_free_certificate_credentials,
    wow64_schan_get_application_protocol,
    wow64_schan_get_cipher_info,
    wow64_schan_get_connection_info,
    schan_get_enabled_protocols,
    schan_get_key_signature_algorithm,
    schan_get_max_message_size,
    schan_get_session_cipher_block_size,
    wow64_schan_get_session_peer_certificate,
    wow64_schan_get_unique_channel_binding,
    wow64_schan_handshake,
    wow64_schan_recv,
    wow64_schan_send,
    wow64_schan_set_application_protocols,
    schan_set_dtls_mtu,
    wow64_schan_set_session_target,
    schan_set_dtls_timeouts,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count);

#endif /* _WIN64 */

#endif /* __PS4_WINE__ */
