// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 webdav-server contributors
//
// This file is part of webdav-server, free software distributed under the GNU
// General Public License version 3 or later, WITHOUT ANY WARRANTY.  See the
// LICENSE file in the project root for the full license text.

#pragma once

#include <string>
#include <string_view>
#include <filesystem>
#include <unordered_map>

namespace fs = std::filesystem;

namespace html_dir {

// Generate a nice HTML directory listing page.
// 'media_tokens': optional map from filename → mtoken for auth-bypassed thumbnails.
std::string generate(std::string_view path, const fs::path& resolved_path,
                     std::string_view server_origin = "",
                     const std::unordered_map<std::string, std::string>* media_tokens = nullptr);

} // namespace html_dir
