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
#ifdef CHTTP_ENABLE_HTTP3
#include "chttp/http/http3_client.hpp"
#endif

// WebSocket (RFC 6455 + AVX2/SSE2 SIMD + BroadcastHub + WsClient)
#include "chttp/ws/websocket.hpp"
#include "chttp/ws/ws_client.hpp"

// JSON (simdjson On-Demand + yyjson DOM/Writer + Zero-Allocation SIMD JsonWriter)
#include "chttp/json/json.hpp"
#include "chttp/json/yyjson_wrapper.hpp"
