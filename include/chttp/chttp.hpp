#pragma once

// ============================================================================
// Chttp — All-In-One Umbrella Header
// ----------------------------------------------------------------------------
// Includes every public header of the Chttp ultra-high-performance framework.
// ============================================================================

#include "chttp/net.hpp"

// TLS Layer (OpenSSL TLS 1.3 + Memory BIO + ALPN h2/http/1.1)
#include "chttp/tls/tls_context.hpp"

// HTTP/1.1, HTTP/2, Router, Server & Client
#include "chttp/http/http_types.hpp"
#include "chttp/http/http1_parser.hpp"
#include "chttp/http/http1_builder.hpp"
#include "chttp/http/http2_codec.hpp"
#include "chttp/http/http2_session.hpp"
#include "chttp/http/router.hpp"
#include "chttp/http/http_server.hpp"
#include "chttp/http/http_client.hpp"
#include "chttp/http/async_client.hpp"
#if defined(CHTTP_ENABLE_HTTP2_CLIENT) && CHTTP_ENABLE_HTTP2_CLIENT
#include "chttp/http/http2_client.hpp"
#endif
#ifdef CHTTP_ENABLE_HTTP3
#include "chttp/http/http3_client.hpp"
#include "chttp/http/http3_server.hpp"
#endif

// WebSocket (RFC 6455 + AVX2/SSE2 SIMD + BroadcastHub + TopicTree + Extensions + WsClient)
#include "chttp/ws/websocket.hpp"
#include "chttp/ws/ws_client.hpp"
#include "chttp/ws/ws_extensions.hpp"
#if defined(CHTTP_ENABLE_WS_PUBSUB) && CHTTP_ENABLE_WS_PUBSUB
#include "chttp/ws/topic_tree.hpp"
#endif

// JSON (simdjson On-Demand + yyjson DOM/Writer + Zero-Allocation SIMD JsonWriter)
#include "chttp/json/json.hpp"
#include "chttp/json/yyjson_wrapper.hpp"
#if defined(CHTTP_ENABLE_JSON_EXTRA) && CHTTP_ENABLE_JSON_EXTRA
#include "chttp/json/json_fast.hpp"
#endif

// Security (SipHash-2-4, Lock-Free Token Bucket, Bounded Per-IP Limiter)
#if defined(CHTTP_ENABLE_SECURITY) && CHTTP_ENABLE_SECURITY
#include "chttp/security/siphash.hpp"
#include "chttp/security/rate_limiter.hpp"
#include "chttp/security/ip_limiter.hpp"
#endif

// HTTP Utilities (URL Codec, Cookies, Multipart)
#if defined(CHTTP_ENABLE_HTTP_UTILS) && CHTTP_ENABLE_HTTP_UTILS
#include "chttp/http/url_codec.hpp"
#include "chttp/http/cookie.hpp"
#include "chttp/http/multipart.hpp"
#endif

// Optional gzip Compression (zlib)
#if defined(CHTTP_ENABLE_COMPRESSION) && CHTTP_ENABLE_COMPRESSION
#include "chttp/http/compression.hpp"
#endif
