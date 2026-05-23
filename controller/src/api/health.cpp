// SPDX-License-Identifier: Apache-2.0
#include "api/health.hpp"

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/HttpTypes.h>
#include <json/value.h>

#include <functional>
#include <string_view>

namespace acc::api {

namespace {

constexpr std::string_view kVersion = "0.0.1";

void healthHandler(
    const drogon::HttpRequestPtr& /*req*/,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback)
{
    Json::Value body;
    body["status"]  = "ok";
    body["version"] = std::string{kVersion};

    auto resp = drogon::HttpResponse::newHttpJsonResponse(body);
    resp->setStatusCode(drogon::k200OK);
    callback(resp);
}

}  // namespace

void registerHealthRoutes(drogon::HttpAppFramework& app)
{
    app.registerHandler("/health", &healthHandler, {drogon::Get});
}

}  // namespace acc::api
