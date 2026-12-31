#include <drogon/drogon.h>
#include "json.hpp"
using namespace drogon;
int main() {
    auto &srv = app();
    srv.addListener("127.0.0.1", std::atoi(std::getenv("PORT"))).setThreadNum(2);
    srv.registerHandler("/plaintext", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
        auto r = HttpResponse::newHttpResponse();
        r->setContentTypeCode(CT_TEXT_PLAIN);
        r->setBody("Hello, World!");
        cb(r);
    }, {Get});
    srv.registerHandler("/json", [](const HttpRequestPtr&, std::function<void(const HttpResponsePtr&)>&& cb) {
        auto r = HttpResponse::newHttpResponse();
        r->setContentTypeCode(CT_APPLICATION_JSON);
        r->setBody(encode_message());
        cb(r);
    }, {Get});
    srv.run();
}
