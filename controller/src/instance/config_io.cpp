// SPDX-License-Identifier: MIT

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
        atomicWrite(dir / std::filesystem::path(name), body);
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
        return parseJson(*text, p.string());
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
        cfg.settings = settingsFromJson(parseJson(*text, p.string()));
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
