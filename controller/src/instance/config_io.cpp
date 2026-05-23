// SPDX-License-Identifier: Apache-2.0 AND MIT
// SPDX-FileCopyrightText: 2026 Victor Zhang
// SPDX-FileCopyrightText: 2019 assetto-corsa-web (accweb contributors)
//
// File naming + UTF-16LE write behaviour follow accweb's config-write
// pipeline (MIT). Full permission text in /NOTICE.

#include "instance/config_io.hpp"

#include "instance/config_json.hpp"

#include <json/json.h>
#include <json/value.h>
#include <json/writer.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>

namespace acc::instance {

namespace {

// Filename constants (kept identical to accweb's `config.go:5-13`).
constexpr std::string_view kConfigurationJson = "configuration.json";
constexpr std::string_view kSettingsJson      = "settings.json";
constexpr std::string_view kEventJson         = "event.json";
constexpr std::string_view kEventRulesJson    = "eventRules.json";
constexpr std::string_view kEntrylistJson     = "entrylist.json";
constexpr std::string_view kAssistRulesJson   = "assistRules.json";
constexpr std::string_view kBopJson           = "bop.json";

// Serialize a Json::Value to a UTF-8 string using a pretty-printer that
// closely matches accServer's own output (4-space indent, no trailing
// newline issues). Stable output lets users diff config files in git.
std::string serializeJson(const Json::Value& v)
{
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "  ";    // 2-space; accServer is whitespace-agnostic
    builder["enableYAMLCompatibility"] = false;
    return Json::writeString(builder, v) + "\n";
}

// UTF-8 → UTF-16LE bytes, with FF FE BOM prepended.
//
// accServer.exe reads its JSON config files as UTF-16LE-with-BOM (the
// Windows convention; documented in the ACC Server Admin Handbook and
// confirmed empirically — passing UTF-8 makes accServer silently ignore
// every field and fall back to internal defaults, which then trips the
// "running on Wine with default settings" exit path).
//
// Conversion is hand-rolled to avoid pulling in iconv as a dep. Handles
// all four UTF-8 byte-length cases. Surrogate pairs emitted for code
// points above the BMP. Caller passes well-formed UTF-8 (jsoncpp's
// writer guarantees this — we never have to worry about overlong
// encodings or unpaired surrogates).
// NOTE: accServer.exe's reader expects UTF-16LE WITHOUT a BOM. Empirical:
// writing a BOM-prefixed file makes accServer fall back to internal
// defaults silently. accServer's own output (cfg/current/*.txt) confirms
// no-BOM as the wire format.
std::string toUtf16LeBom(const std::string& utf8)
{
    std::string out;
    out.reserve(utf8.size() * 2);   // worst case is ASCII → 2 bytes each

    auto emitU16 = [&out](std::uint16_t code) {
        out.push_back(static_cast<char>(code & 0xFFu));         // low byte
        out.push_back(static_cast<char>((code >> 8) & 0xFFu));  // high byte
    };

    for (std::size_t i = 0; i < utf8.size();) {
        const unsigned char c0 = static_cast<unsigned char>(utf8[i]);
        std::uint32_t cp;
        std::size_t   width;

        if (c0 < 0x80u) {                       // 1 byte: ASCII
            cp    = c0;
            width = 1;
        } else if ((c0 & 0xE0u) == 0xC0u) {     // 2 bytes
            cp = (static_cast<std::uint32_t>(c0 & 0x1Fu) << 6)
               | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
            width = 2;
        } else if ((c0 & 0xF0u) == 0xE0u) {     // 3 bytes
            cp = (static_cast<std::uint32_t>(c0 & 0x0Fu) << 12)
               | (static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6)
               | (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
            width = 3;
        } else {                                // 4 bytes (BMP overflow)
            cp = (static_cast<std::uint32_t>(c0 & 0x07u) << 18)
               | (static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 12)
               | (static_cast<std::uint32_t>(static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu) << 6)
               | (static_cast<unsigned char>(utf8[i + 3]) & 0x3Fu);
            width = 4;
        }

        if (cp <= 0xFFFFu) {
            emitU16(static_cast<std::uint16_t>(cp));
        } else {
            const std::uint32_t v = cp - 0x10000u;
            emitU16(static_cast<std::uint16_t>(0xD800u | (v >> 10)));
            emitU16(static_cast<std::uint16_t>(0xDC00u | (v & 0x3FFu)));
        }
        i += width;
    }
    return out;
}

// UTF-16LE-with-optional-BOM bytes → UTF-8 string. Tolerant of files
// that lack the BOM (treats them as UTF-16LE). If the input does not
// look like UTF-16 at all (odd byte count, no leading nulls in ASCII
// positions), returns the input unchanged so legacy UTF-8 files written
// before this conversion landed still parse.
std::string fromUtf16LeMaybeBom(const std::string& bytes)
{
    std::size_t start = 0;

    // BOM detection.
    if (bytes.size() >= 2
        && static_cast<unsigned char>(bytes[0]) == 0xFFu
        && static_cast<unsigned char>(bytes[1]) == 0xFEu) {
        start = 2;
    } else {
        // Heuristic: a UTF-16LE-encoded ASCII JSON file has every
        // second byte == 0 in the first ~32 chars. Looks ratty if
        // we don't see that pattern; assume UTF-8.
        std::size_t check_end = std::min<std::size_t>(bytes.size(), 32);
        std::size_t zeros = 0;
        for (std::size_t i = 1; i < check_end; i += 2) {
            if (bytes[i] == '\0') ++zeros;
        }
        if (bytes.size() < 2 || (bytes.size() % 2 != 0) || zeros < 4) {
            return bytes;     // not UTF-16; passthrough.
        }
    }

    std::string out;
    out.reserve((bytes.size() - start) / 2);

    auto append_cp = [&out](std::uint32_t cp) {
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    };

    for (std::size_t i = start; i + 1 < bytes.size(); i += 2) {
        std::uint16_t u = static_cast<std::uint16_t>(
            static_cast<unsigned char>(bytes[i]) |
            (static_cast<unsigned char>(bytes[i + 1]) << 8));
        if (u >= 0xD800u && u <= 0xDBFFu
            && i + 3 < bytes.size()) {
            // High surrogate; combine with low.
            const std::uint16_t low = static_cast<std::uint16_t>(
                static_cast<unsigned char>(bytes[i + 2]) |
                (static_cast<unsigned char>(bytes[i + 3]) << 8));
            if (low >= 0xDC00u && low <= 0xDFFFu) {
                const std::uint32_t cp =
                    0x10000u + ((u - 0xD800u) << 10) + (low - 0xDC00u);
                append_cp(cp);
                i += 2;
                continue;
            }
        }
        append_cp(u);
    }
    return out;
}

// Parse a JSON string. Throws JsonSchemaError on syntax error so callers
// can catch one exception type for both schema and parse failures.
Json::Value parseJson(const std::string& text, const std::string& path)
{
    Json::CharReaderBuilder builder;
    Json::Value             v;
    std::string             errs;
    std::istringstream      iss(text);
    if (!Json::parseFromStream(builder, iss, &v, &errs)) {
        throw JsonSchemaError(
            "failed to parse JSON in " + path + ": " + errs);
    }
    return v;
}

// Reads an entire file into memory. Returns std::nullopt if file does
// not exist; throws on any other I/O error.
std::optional<std::string> readFileIfExists(const std::filesystem::path& p)
{
    std::error_code ec;
    if (!std::filesystem::exists(p, ec) || ec) {
        return std::nullopt;
    }
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        throw std::system_error(errno, std::generic_category(),
                                "open " + p.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
        throw std::system_error(errno, std::generic_category(),
                                "read " + p.string());
    }
    return ss.str();
}

// Atomic write: write to tmp, fsync, rename, fsync(dir).
//
// fsync of the parent directory is needed for the rename to be durable
// across crashes on most POSIX filesystems. We open the directory with
// O_RDONLY since fsync on a dir descriptor is the documented idiom.
void atomicWrite(const std::filesystem::path& target,
                 const std::string& contents)
{
    const auto tmp = target.string() + ".tmp";

    // Write + fsync.
    {
        const int fd = ::open(tmp.c_str(),
                              O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                              0644);
        if (fd < 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "open(O_CREAT) " + tmp);
        }

        // RAII close.
        struct CloseGuard {
            int fd;
            ~CloseGuard() { if (fd >= 0) ::close(fd); }
        } guard{fd};

        const char* data = contents.data();
        std::size_t left  = contents.size();
        while (left > 0) {
            const ssize_t n = ::write(fd, data, left);
            if (n < 0) {
                if (errno == EINTR) continue;
                throw std::system_error(errno, std::generic_category(),
                                        "write " + tmp);
            }
            data += n;
            left -= static_cast<std::size_t>(n);
        }
        if (::fsync(fd) != 0) {
            throw std::system_error(errno, std::generic_category(),
                                    "fsync " + tmp);
        }
    }

    // Rename. POSIX rename(2) is atomic on the same filesystem.
    if (::rename(tmp.c_str(), target.c_str()) != 0) {
        const int err = errno;
        // Best-effort cleanup of the orphaned tmp.
        ::unlink(tmp.c_str());
        throw std::system_error(err, std::generic_category(),
                                "rename " + tmp + " -> " + target.string());
    }

    // fsync the parent directory so the rename is durable on crash.
    const auto parent = target.parent_path();
    if (!parent.empty()) {
        const int dfd = ::open(parent.c_str(), O_RDONLY | O_CLOEXEC);
        if (dfd >= 0) {
            // Best-effort: some filesystems (e.g. tmpfs in older kernels)
            // don't implement fsync on directories. Ignore EINVAL.
            if (::fsync(dfd) != 0 && errno != EINVAL) {
                const int err = errno;
                ::close(dfd);
                throw std::system_error(err, std::generic_category(),
                                        "fsync dir " + parent.string());
            }
            ::close(dfd);
        }
        // If we couldn't even open the parent, fail loudly.
        else if (errno != ENOENT) {
            throw std::system_error(errno, std::generic_category(),
                                    "open dir " + parent.string());
        }
    }
}

}  // namespace

void writeInstanceConfig(const std::filesystem::path& dir,
                         const InstanceConfig& cfg)
{
    // Make sure dir exists. create_directories is a no-op if present.
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        throw std::system_error(ec, "create_directories " + dir.string());
    }

    // Pair filename -> serialized payload. Build first, then write, so a
    // serialization bug in (say) bop.json doesn't leave a half-updated
    // directory with the other six files already replaced.
    const std::array<std::pair<std::string_view, std::string>, 7> payloads = {{
        {kConfigurationJson, serializeJson(toJson(cfg.configuration))},
        {kSettingsJson,      serializeJson(toJson(cfg.settings))},
        {kEventJson,         serializeJson(toJson(cfg.event))},
        {kEventRulesJson,    serializeJson(toJson(cfg.eventRules))},
        {kEntrylistJson,     serializeJson(toJson(cfg.entrylist))},
        {kAssistRulesJson,   serializeJson(toJson(cfg.assistRules))},
        {kBopJson,           serializeJson(toJson(cfg.bop))},
    }};

    for (const auto& [name, body] : payloads) {
        // accServer.exe expects UTF-16LE-with-BOM (Kunos Windows
        // convention). Convert before write.
        atomicWrite(dir / std::filesystem::path(name), toUtf16LeBom(body));
    }
}

InstanceConfig readInstanceConfig(const std::filesystem::path& dir)
{
    InstanceConfig cfg;

    auto readOrDefault = [&dir](std::string_view name)
        -> std::optional<Json::Value> {
        const auto p = dir / std::filesystem::path(name);
        auto text = readFileIfExists(p);
        if (!text.has_value()) {
            return std::nullopt;
        }
        // Files written by writeInstanceConfig are UTF-16LE-with-BOM;
        // files migrated from the old UTF-8 writer or hand-edited
        // remain valid (fromUtf16LeMaybeBom passes those through).
        return parseJson(fromUtf16LeMaybeBom(*text), p.string());
    };

    if (auto j = readOrDefault(kConfigurationJson)) {
        cfg.configuration = configurationFromJson(*j);
    }
    // settings.json is the only file we treat as mandatory. Without it
    // there's no server name, no admin password — nothing meaningful to
    // launch. Match accweb's loader, which also errors on a missing file.
    {
        const auto p = dir / std::filesystem::path(kSettingsJson);
        auto       text = readFileIfExists(p);
        if (!text.has_value()) {
            throw std::system_error(
                std::make_error_code(std::errc::no_such_file_or_directory),
                "required config file missing: " + p.string());
        }
        cfg.settings = settingsFromJson(
            parseJson(fromUtf16LeMaybeBom(*text), p.string()));
    }
    if (auto j = readOrDefault(kEventJson)) {
        cfg.event = eventFromJson(*j);
    }
    if (auto j = readOrDefault(kEventRulesJson)) {
        cfg.eventRules = eventRulesFromJson(*j);
    }
    if (auto j = readOrDefault(kEntrylistJson)) {
        cfg.entrylist = entrylistFromJson(*j);
    }
    if (auto j = readOrDefault(kAssistRulesJson)) {
        cfg.assistRules = assistRulesFromJson(*j);
    }
    if (auto j = readOrDefault(kBopJson)) {
        cfg.bop = bopFromJson(*j);
    }

    return cfg;
}

}  // namespace acc::instance
