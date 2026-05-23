// SPDX-License-Identifier: Apache-2.0
//
// GET /health — liveness probe.
//
// Style note: this project uses Drogon's `app().registerHandler` style for
// route registration (see src/main.cpp) rather than the macro-based
// `HttpController` subclasses. Rationale: registration is centralized,
// trivially greppable, and avoids the macro magic of DrogonController.
//
// Each module exposes a free function `registerXxxRoutes(HttpAppFramework&)`
// that wires its endpoints. main.cpp calls them all at startup.

#pragma once

namespace drogon {
class HttpAppFramework;
}  // namespace drogon

namespace acc::api {

// Registers GET /health on the supplied Drogon app instance.
void registerHealthRoutes(drogon::HttpAppFramework& app);

}  // namespace acc::api
