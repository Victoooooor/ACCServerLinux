// SPDX-License-Identifier: Apache-2.0

#include "wiring/spa_fallback.hpp"

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>

#include <trantor/utils/Logger.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace acc::wiring {

namespace {

// Build the placeholder body once. Returned when index.html is missing —
// the operator sees something useful in their browser instead of an
// opaque 404, and curl-based smoke tests still get a 200.
drogon::HttpResponsePtr buildPlaceholderIndex()
{
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(drogon::k200OK);
    resp->setContentTypeCode(drogon::CT_TEXT_HTML);
    resp->setBody(
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<title>ACC Controller</title></head><body>"
        "<h1>ACC Controller</h1>"
        "<p>The SPA bundle is not installed at the configured static root. "
        "REST endpoints under <code>/api/</code> are functional; see "
        "<a href=\"/health\"><code>/health</code></a>.</p>"
        "</body></html>");
    return resp;
}

// Read index.html into memory at startup so we don't re-read on every 404.
// The SPA is shipped via the Docker image and never mutates at runtime.
drogon::HttpResponsePtr loadIndex(const fs::path& staticRoot)
{
    const auto idx = staticRoot / "index.html";
    std::error_code ec;
    if (!fs::exists(idx, ec)) {
        LOG_WARN << "SPA fallback: " << idx.string()
                 << " not found; serving placeholder for unmatched GETs";
        return buildPlaceholderIndex();
    }

    std::ifstream in{idx, std::ios::binary};
    if (!in) {
        LOG_WARN << "SPA fallback: failed to open " << idx.string()
                 << "; serving placeholder";
        return buildPlaceholderIndex();
    }
    std::stringstream ss;
    ss << in.rdbuf();

    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(drogon::k200OK);
    resp->setContentTypeCode(drogon::CT_TEXT_HTML);
    resp->setBody(ss.str());
    LOG_INFO << "SPA fallback wired against " << idx.string()
             << " (" << ss.str().size() << " bytes)";
    return resp;
}

}  // namespace

void registerSpaFallback(drogon::HttpAppFramework& app,
                         const fs::path& staticRoot)
{
    // Cache the index response once. Captured by value in the lambda so
    // its lifetime is tied to the closure (lives as long as the app does).
    auto cachedIndex = loadIndex(staticRoot);

    // Also cache the JSON 404 used for /api/ misses. Drogon doesn't ship
    // an out-of-the-box "method-or-path-based 404", so we discriminate
    // here and return JSON when the request looks like an API call.
    auto apiNotFound = drogon::HttpResponse::newHttpResponse();
    apiNotFound->setStatusCode(drogon::k404NotFound);
    apiNotFound->setContentTypeCode(drogon::CT_APPLICATION_JSON);
    apiNotFound->setBody(R"({"error":"not found"})");

    // NOTE: do NOT call setCustom404Page() — it takes precedence over
    // setCustomErrorHandler for 404s and would short-circuit our API-vs-SPA
    // path discrimination. The handler below does both branches itself.

    // The single hook Drogon exposes for "everything else" is
    // setCustomErrorHandler — wire it to switch on the path prefix.
    app.setCustomErrorHandler(
        [cachedIndex, apiNotFound](drogon::HttpStatusCode code,
                                   const drogon::HttpRequestPtr& req)
            -> drogon::HttpResponsePtr {
            // Non-404 codes are echoed back with a minimal JSON envelope so
            // we don't accidentally HTML-encode a backend error.
            if (code != drogon::k404NotFound) {
                auto resp = drogon::HttpResponse::newHttpResponse();
                resp->setStatusCode(code);
                resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
                resp->setBody(
                    std::string{"{\"error\":\"http "} +
                    std::to_string(static_cast<int>(code)) + "\"}");
                return resp;
            }
            const auto& path = req->path();
            // API misses or non-GET get JSON 404; everything else is an
            // SPA path -> serve index.html.
            if (path.size() >= 5 && path.compare(0, 5, "/api/") == 0) {
                return apiNotFound;
            }
            if (req->method() != drogon::Get) {
                return apiNotFound;
            }
            return cachedIndex;
        });
}

}  // namespace acc::wiring
