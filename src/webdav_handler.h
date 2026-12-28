// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 webdav-server contributors
//
// This file is part of webdav-server, free software distributed under the GNU
// General Public License version 3 or later, WITHOUT ANY WARRANTY.  See the
// LICENSE file in the project root for the full license text.

#pragma once

#include "http_parser.h"
#include <filesystem>
#include <string>
#include <optional>
#include <mutex>
#include <unordered_map>

namespace fs = std::filesystem;

class WebDavHandler {
public:
    WebDavHandler(const fs::path& root_dir, bool allow_browser = true,
                  std::optional<std::string> username = std::nullopt,
                  std::optional<std::string> password = std::nullopt);

    // Handle an HTTP request, return the response
    http::Response handle(const http::Request& req);

    // The root directory being served
    const fs::path& root_dir() const { return root_dir_; }

private:
    struct LockInfo {
        std::string token;
        int64_t expiry_sec;   // Unix 秒；过期后视为不存在
    };

    fs::path root_dir_;
    bool allow_browser_;
    std::optional<std::string> username_;
    std::optional<std::string> password_;
    mutable std::mutex locks_mutex_;
    // mutable：is_locked()/purge_expired_locks_locked() 是 const 查询方法，
    // 但需要在内部清除已过期锁（语义上是维护锁表的一致性，非修改用户可见状态）
    mutable std::unordered_map<std::string, LockInfo> locks_;

    // 清理已过期的锁（调用方需持有 locks_mutex_）
    void purge_expired_locks_locked() const;

    // Check HTTP Basic auth; returns true if authorized (or auth not configured)
    bool check_auth(const http::Request& req, const fs::path& resolved_path);

    // Generate a short-lived token for unauthenticated media access
    [[nodiscard]] std::string generate_media_token(const fs::path& filepath) const;

    // Verify a media token is valid for the given file
    [[nodiscard]] bool verify_media_token(const fs::path& filepath, std::string_view token) const;

    static bool is_browser_request(const http::Request& req);
    static bool prefers_html(const http::Request& req);

    // Serve an HTML5 media player page for video/audio files
    http::Response serve_media_player_page(const http::Request& req, const fs::path& resolved);

    // Serve a thumbnail for a media file
    http::Response handle_thumbnail(const http::Request& req);

    // WebDAV method handlers
    http::Response handle_options(const http::Request& req, const fs::path& resolved);
    http::Response handle_get(const http::Request& req, const fs::path& resolved);
    http::Response handle_head(const http::Request& req, const fs::path& resolved);
    http::Response handle_put(const http::Request& req, const fs::path& resolved);
    http::Response handle_delete(const http::Request& req, const fs::path& resolved);
    http::Response handle_mkcol(const http::Request& req, const fs::path& resolved);
    http::Response handle_propfind(const http::Request& req, const fs::path& resolved);
    http::Response handle_move(const http::Request& req, const fs::path& resolved);
    http::Response handle_copy(const http::Request& req, const fs::path& resolved);
    http::Response handle_lock_unlock(const http::Request& req, const fs::path& resolved);
    bool is_locked(const fs::path& path) const;

    // 解析 Destination 头里的 host 部分（无 scheme 的相对路径返回 nullopt）
    // 用于校验 MOVE/COPY 的目标主机是否就是本服务器
    static std::optional<std::string> parse_dest_host(std::string_view dest);

    // 从 Destination 头提取纯路径（去掉 scheme://host 前缀）
    static std::string extract_dest_path(std::string_view dest);

    // Build common response headers
    void add_common_headers(http::Response& resp);
    void add_dav_header(http::Response& resp);

    // Add security-related headers to HTML responses
    static void add_security_headers(http::Response& resp);

    // Generate error response (message is HTML-escaped now)
    http::Response error_response(int code, std::string_view message = {});
};
