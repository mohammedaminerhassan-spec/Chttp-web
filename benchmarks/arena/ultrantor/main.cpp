#include <ultrantor/ultrantor.h>

#include <csignal>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

using namespace ultrantor;
using namespace ultrantor::http;

namespace
{
EventLoop *g_mainLoop = nullptr;

void onStopSignal(int) noexcept
{
    if (g_mainLoop)
        g_mainLoop->quit();
}
}  // namespace

int main()
{
#if defined(__GLIBC__)
    // Single malloc arena avoids per-thread arena RSS overhead on Linux glibc.
    ::mallopt(M_ARENA_MAX, 1);
#endif

    const std::string host = std::getenv("BIND_ALL") ? "0.0.0.0" : "127.0.0.1";
    std::uint16_t port = 8080;
    if (const char *p = std::getenv("PORT"))
    {
        const int pv = std::atoi(p);
        if (pv > 0 && pv <= 65535)
            port = static_cast<std::uint16_t>(pv);
    }

    std::size_t threads = std::thread::hardware_concurrency();
    if (threads == 0)
        threads = 1;
    if (const char *t = std::getenv("THREADS"))
    {
        const int tv = std::atoi(t);
        if (tv > 0)
            threads = static_cast<std::size_t>(tv);
    }

    const bool includeHeaders = std::getenv("HTTP_HEADERS") != nullptr;

    EventLoop mainLoop;
    g_mainLoop = &mainLoop;
    std::signal(SIGINT, onStopSignal);
    std::signal(SIGTERM, onStopSignal);

    HttpServer server(&mainLoop, InetAddress(host, port), "ultrantor-bench");
    server.setIoLoopNum(threads > 1 ? threads - 1 : 0);
    server.setReusePortAcceptors(true);
    if (const char *pt = std::getenv("PIN_THREADS"))
        server.setThreadPerCoreAffinity(std::atoi(pt) != 0);
    server.setDateHeaderEnabled(includeHeaders);

    if (std::getenv("API_WORKLOAD"))
    {
        server.route(
            HttpMethod::kGet,
            "/large",
            [](const HttpRequestView &, HttpResponseWriter &res) {
                static const std::string kLargeJson =
                    std::string("{\"data\":\"") + std::string(100000, 'a') +
                    "\"}";
                res.sendJson(kLargeJson);
            });

        server.route(
            HttpMethod::kPost,
            "/api/:id",
            [](const HttpRequestView &req, HttpResponseWriter &res) {
#if ULTRANTOR_ENABLE_FAST_JSON
                char poolBuf[2048];
                auto doc = json::YyJsonDoc::parseWithPool(
                    req.body, poolBuf, sizeof(poolBuf));
                if (!doc || doc.getInt("id", -1) != 123)
                {
                    res.sendText("invalid payload", 400);
                    return;
                }
#endif
                res.sendJson(req.body);
            });
    }

    if (std::getenv("ROUTE_SET"))
    {
        const bool shortRoutes = std::getenv("SHORT_ROUTES") != nullptr;
        for (int i = 1000; i < 1512; ++i)
        {
            const std::string id = std::to_string(i);
            const std::string path =
                shortRoutes ? ("/r/" + id) : ("/api/v1/" + id + "/summary");
            server.route(
                HttpMethod::kGet,
                path,
                [id](const HttpRequestView &, HttpResponseWriter &res) {
                    res.sendText(id);
                });
        }
    }

    server.route(
        HttpMethod::kGet,
        "/plaintext",
        [](const HttpRequestView &, HttpResponseWriter &res) {
            res.sendText("Hello, World!");
        });

    server.route(
        HttpMethod::kGet,
        "/json",
        [](const HttpRequestView &, HttpResponseWriter &res) {
#if ULTRANTOR_ENABLE_FAST_JSON
            char docPool[512];
            char outPool[256];
            json::YyJsonMutDoc doc(docPool, sizeof(docPool));
            if (auto *obj = doc.createObj())
            {
                doc.addStr(obj, "message", "Hello, World!");
                std::size_t outLen = 0;
                if (char *out =
                        doc.writeWithPool(outLen, outPool, sizeof(outPool)))
                {
                    res.sendJson(std::string_view(out, outLen));
                    return;
                }
            }
#endif
            res.sendJson("{\"message\":\"Hello, World!\"}");
        });

    server.start();
    mainLoop.loop();
    server.stop();
    g_mainLoop = nullptr;
    return 0;
}
