// SPDX-License-Identifier: Apache-2.0
//
// SPA fallback: any GET that didn't match an API route or a real static
// file should serve index.html so react-router can handle the client-side
// route. Without this, `/instances/abc-123` reloads return a 404 from
// Drogon's static-file handler.
//
// Implementation strategy:
//   We register a catch-all GET handler via `setCustom404Page` (Drogon's
//   own hook). The 404 page is a precomputed HttpResponse pointing at
//   index.html in the configured static root — Drogon serves it without
//   the URL rewrite the static-file handler would do. We DO NOT remap
//   /api/* requests (those should genuinely 404 JSON); the handler checks
//   the path prefix before substituting.

#pragma once

#include <filesystem>

namespace drogon {
class HttpAppFramework;
}

namespace acc::wiring {

// Wire the SPA fallback. Safe to call even when staticRoot/index.html
// doesn't exist — the handler logs a one-time warning and returns a
// minimal placeholder so the controller doesn't crash on a misconfig.
void registerSpaFallback(drogon::HttpAppFramework& app,
                         const std::filesystem::path& staticRoot);

}  // namespace acc::wiring
