// SPDX-License-Identifier: Apache-2.0 AND MIT
// SPDX-FileCopyrightText: 2026 Victor Zhang
// SPDX-FileCopyrightText: 2019 assetto-corsa-web (accweb contributors)
//
// File-naming + write-behaviour patterns derived from accweb (MIT).
// Full permission text in /NOTICE.
//
// Disk persistence for an InstanceConfig.
//
// One ACC instance lives in a directory. The seven JSON files that
// accServer.exe reads sit at the root of that directory using the names
// declared in kConfigFilenames (see config_io.cpp). This module reads and
// writes the whole set.
//
// Naming map (Go struct -> on-disk filename):
//   ConfigurationConfig -> configuration.json
//   SettingsConfig      -> settings.json
//   EventConfig         -> event.json
//   EventRulesConfig    -> eventRules.json
//   EntrylistConfig     -> entrylist.json
//   AssistRulesConfig   -> assistRules.json
//   BopConfig           -> bop.json
//
// These filenames are the contract accServer enforces — do NOT rename.
//
// Atomicity: each write goes to "<name>.tmp" in the same directory, fsync
// flushes the file content, rename atomically replaces the target. The
// containing directory is fsync'd after the rename so the directory entry
// is durable on crash. Multi-file writes are NOT atomic as a set — a
// crash mid-batch leaves some files updated and others not. We accept
// this because (a) accServer reads all seven sequentially at startup
// and a partial write would be caught by its own validator, and (b) the
// alternative (rename a whole directory) breaks bind-mount workflows.
//
// Encoding: plain UTF-8 (not UTF-16LE-with-BOM like accweb writes for
// Windows accServer.exe). When we wire up to the Wine-running ACC server
// we'll need to add a UTF-16 transcode pass — TODO for a later task.

#pragma once

#include "instance/config.hpp"

#include <filesystem>

namespace acc::instance {

// Writes all seven JSON files into `dir`. Creates `dir` if it doesn't
// exist (errors if creation fails). Throws std::system_error or
// JsonSchemaError on failure.
void writeInstanceConfig(const std::filesystem::path& dir,
                         const InstanceConfig& cfg);

// Reads all seven JSON files from `dir`. Missing files use defaults
// (matches accweb's `loader.go` behaviour for new-instance bootstrap),
// EXCEPT settings.json which is required (no server is meaningful
// without a server name). Throws JsonSchemaError on malformed JSON.
InstanceConfig readInstanceConfig(const std::filesystem::path& dir);

}  // namespace acc::instance
