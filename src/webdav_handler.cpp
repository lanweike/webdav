// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 webdav-server contributors
//
// This file is part of webdav-server, free software distributed under the GNU
// General Public License version 3 or later, WITHOUT ANY WARRANTY.  See the
// LICENSE file in the project root for the full license text.

#include "webdav_handler.h"
#include "file_ops.h"
#include "xml_utils.h"
#include "html_dir.h"
#include "thumbnail.h"
#include "utils.h"
#include <iostream>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <unistd.h>
#include <fcntl.h>
#include <sys/statvfs.h>

// Threshold: bodies larger than this are streamed to disk instead of buffered
static constexpr size_t STREAMING_PUT_THRESHOLD = 65536;  // 64 KiB

WebDavHandler::WebDavHandler(const fs::path& root_dir, bool allow_browser,
                             std::optional<std::string> username,
                             std::optional<std::string> password)
    : root_dir_(fs::absolute(root_dir).lexically_normal())
    , allow_browser_(allow_browser)
    , username_(std::move(username))
    , password_(std::move(password))
{
    if (!file_ops::exists(root_dir_)) {
        file_ops::create_directory(root_dir_);
    }
    std::cout << "[INFO] Serving directory: " << root_dir_ << std::endl;
    if (username_ && password_) {
        std::cout << "[INFO] Authentication enabled (user: " << *username_ << ")" << std::endl;
    }
}

// ── HTML escape helper ───────────────────────────────────────────────────────

static std::string escape_html(std::string_view s) {
    std::string result;
    result.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '&': result += "&amp;"; break;
        case '<': result += "&lt;"; break;
        case '>': result += "&gt;"; break;
        case '"': result += "&quot;"; break;
        default:  result.push_back(c); break;
        }
    }
    return result;
}

// ── Trailing slash helper ────────────────────────────────────────────────────

// std::filesystem::path::parent_path() treats "foo/" as having filename ""
// and returns "foo" as the parent — which is wrong for our use case.
// This strips trailing slashes so parent_path() returns the real parent.
static fs::path strip_trailing_slash(const fs::path& p) {
    std::string s = p.string();
    if (s.size() > 1 && s.back() == '/') {
        // Also strip the root path case (should never happen)
        return s.substr(0, s.size() - 1);
    }
    return p;
}

// ── 恒定时间字符串比较（防 timing 侧信道）──────────────────────────────
static bool constant_time_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

// ── 磁盘空间预检：目标文件系统剩余空间是否足够容纳 size 字节 ──────────
// 无法获取（如 statvfs 失败）时放行，由后续 write 报错兜底。
static bool has_free_space(const fs::path& p, uint64_t size) {
    struct statvfs sv;
    if (::statvfs(p.parent_path().c_str(), &sv) != 0) return true;
    unsigned long long avail = static_cast<unsigned long long>(sv.f_bavail) * sv.f_frsize;
    return avail >= size;
}

// ── 当前 Unix 秒（用于锁超时判断）──────────────────────────────────────
static int64_t unix_now_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// ── Auth ─────────────────────────────────────────────────────────────────────

bool WebDavHandler::check_auth(const http::Request& req, const fs::path& resolved_path) {
    if (!username_ || !password_) return true;

    // ── Media token check (for player page subresource requests) ─────────
    auto token_start = req.query.find("mtoken=");
    if (token_start != std::string::npos) {
        std::string token = req.query.substr(token_start + 7);
        auto amp = token.find('&');
        if (amp != std::string::npos) token.resize(amp);
        if (!token.empty() && verify_media_token(resolved_path, token)) {
            return true;
        }
    }

    // ── Standard HTTP Basic auth ─────────────────────────────────────────
    auto auth_hdr = req.header("Authorization");
    if (!auth_hdr) return false;

    std::string_view auth = *auth_hdr;
    if (auth.size() < 6 || !utils::iequals(auth.substr(0, 6), "Basic ")) {
        return false;
    }

    std::string decoded = utils::base64_decode(auth.substr(6));
    auto colon = decoded.find(':');
    if (colon == std::string::npos) return false;

    std::string user = decoded.substr(0, colon);
    std::string pass = decoded.substr(colon + 1);

    return constant_time_equal(user, *username_) && constant_time_equal(pass, *password_);
}

// ── Headers ──────────────────────────────────────────────────────────────────

void WebDavHandler::add_common_headers(http::Response& resp) {
    resp.set_header("Server", "WebDAV-Server/1.7 (C++20)");
    resp.set_header("Date", utils::rfc1123_now());
    resp.set_header("Accept-Ranges", "bytes");
}

void WebDavHandler::add_dav_header(http::Response& resp) {
    resp.set_header("DAV", "1, 2");
    resp.set_header("Allow",
        "OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, PROPFIND, PROPPATCH, MOVE, COPY, LOCK, UNLOCK");
}

void WebDavHandler::add_security_headers(http::Response& resp) {
    resp.set_header("X-Content-Type-Options", "nosniff");
    resp.set_header("X-Frame-Options", "DENY");
    resp.set_header("Referrer-Policy", "no-referrer");
}

// ── Error response (message is HTML-escaped to prevent XSS) ──────────────────

http::Response WebDavHandler::error_response(int code, std::string_view message) {
    http::Response resp;
    resp.status_code = code;
    add_common_headers(resp);

    std::string msg(message);
    if (msg.empty()) msg = http::status_message(code);
    std::string safe_msg = escape_html(msg);

    std::string body =
        "<!DOCTYPE html>\r\n<html lang=\"en\">\r\n<head>"
        "<meta charset=\"UTF-8\">"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1.0\">"
        "<title>" + std::to_string(code) + " " + safe_msg + "</title>"
        "<style>body{font-family:sans-serif;max-width:600px;margin:80px auto;padding:20px;}"
        "h1{font-weight:400;color:#c0392b;}</style>"
        "</head>\r\n<body>"
        "<h1>" + std::to_string(code) + " " + safe_msg + "</h1>"
        "<hr><em>WebDAV Server</em></body>\r\n</html>";

    resp.set_content_type("text/html; charset=utf-8");
    resp.set_content_length(body.size());
    add_security_headers(resp);
    resp.body = std::move(body);
    return resp;
}

// ── Browser detection ────────────────────────────────────────────────────────

bool WebDavHandler::is_browser_request(const http::Request& req) {
    auto accept = req.header("Accept");
    if (accept && accept->find("text/html") != std::string_view::npos) {
        return true;
    }
    auto ua = req.header("User-Agent");
    if (ua) {
        std::string_view uav = *ua;
        if (uav.find("Mozilla")   != std::string_view::npos ||
            uav.find("Chrome")    != std::string_view::npos ||
            uav.find("Safari")    != std::string_view::npos ||
            uav.find("Firefox")   != std::string_view::npos ||
            uav.find("Edge")      != std::string_view::npos ||
            uav.find("Edg")       != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

bool WebDavHandler::prefers_html(const http::Request& req) {
    auto accept = req.header("Accept");
    if (!accept) return false;
    return accept->find("text/html") != std::string_view::npos;
}

// ── Media player page ────────────────────────────────────────────────────────

http::Response WebDavHandler::serve_media_player_page(const http::Request& req,
                                                       const fs::path& resolved) {
    std::string filename = resolved.filename().string();
    std::string escaped_name = escape_html(filename);

    bool is_audio = !thumbnail::is_video_file(filename);

    // Build media URL with appropriate query parameter
    std::string media_query;
    if (username_ && password_) {
        std::string token = generate_media_token(resolved);
        media_query = "?mtoken=" + token;
    } else {
        media_query = "?raw=1";
    }

    std::string encoded_path = utils::url_encode(req.path);
    std::string mime = utils::mime_type(resolved.string());
    uintmax_t fsize = file_ops::file_size(resolved);

    std::string html;
    html.reserve(2048);
    html += "<!DOCTYPE html>\r\n<html lang=\"en\">\r\n<head>\r\n";
    html += "<meta charset=\"UTF-8\">\r\n";
    html += "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1.0\">\r\n";
    html += "<title>" + escaped_name + "</title>\r\n";
    html += "<style>\r\n";
    html += "*{box-sizing:border-box;margin:0;padding:0;}\r\n";
    html += "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;";
    html += "background:#1a1a2e;color:#eee;display:flex;flex-direction:column;";
    html += "align-items:center;justify-content:center;min-height:100vh;}\r\n";
    html += ".player-container{width:100%;max-width:960px;padding:20px;}\r\n";
    html += ".header{text-align:center;margin-bottom:20px;}\r\n";
    html += ".header h1{font-size:1.2em;font-weight:400;color:#ccc;word-break:break-all;}\r\n";
    html += ".header .info{font-size:0.85em;color:#888;margin-top:8px;}\r\n";
    html += "video,audio{width:100%;border-radius:8px;box-shadow:0 4px 24px rgba(0,0,0,0.5);";
    html += "background:#000;outline:none;}\r\n";
    html += "audio{min-height:60px;}\r\n";
    html += ".back-link{display:inline-block;margin-top:20px;color:#888;text-decoration:none;";
    html += "font-size:0.9em;transition:color 0.2s;}\r\n";
    html += ".back-link:hover{color:#fff;}\r\n";
    html += "</style>\r\n</head>\r\n<body>\r\n";
    html += "<div class=\"player-container\">\r\n";
    html += "<div class=\"header\">\r\n";
    html += "<h1>" + escaped_name + "</h1>\r\n";
    html += "<div class=\"info\">" + utils::format_size(fsize) + " &bull; " + mime + "</div>\r\n";
    html += "</div>\r\n";

    if (is_audio) {
        html += "<audio controls autoplay preload=\"auto\">\r\n";
        html += "<source src=\"" + encoded_path + media_query + "\" type=\"" + mime + "\">\r\n";
        html += "Your browser does not support the audio element.\r\n";
        html += "</audio>\r\n";
    } else {
        html += "<video controls autoplay preload=\"auto\" playsinline>\r\n";
        html += "<source src=\"" + encoded_path + media_query + "\" type=\"" + mime + "\">\r\n";
        html += "Your browser does not support the video element.\r\n";
        html += "</video>\r\n";
    }

    html += "<a class=\"back-link\" href=\"javascript:history.back()\">&larr; Back to directory</a>\r\n";
    html += "</div>\r\n</body>\r\n</html>\r\n";

    http::Response resp;
    resp.status_code = 200;
    add_common_headers(resp);
    add_security_headers(resp);
    resp.set_content_type("text/html; charset=utf-8");
    resp.set_content_length(html.size());
    resp.body = std::move(html);
    return resp;
}

// ── Media token helpers ──────────────────────────────────────────────────────

static uint64_t djb2_hash(const std::string& data) {
    uint64_t hash = 5381;
    for (char c : data) {
        hash = ((hash << 5) + hash) + static_cast<unsigned char>(c);
    }
    return hash;
}

std::string WebDavHandler::generate_media_token(const fs::path& filepath) const {
    auto now = std::chrono::system_clock::now();
    auto expiry = std::chrono::duration_cast<std::chrono::seconds>(
        now.time_since_epoch()).count() + 3600;  // 1 hour

    std::string key = filepath.string() + "|" + std::to_string(expiry) + "|" + password_.value_or("");
    return std::to_string(expiry) + "_" + std::to_string(djb2_hash(key));
}

bool WebDavHandler::verify_media_token(const fs::path& filepath, std::string_view token) const {
    auto underscore = token.find('_');
    if (underscore == std::string_view::npos) return false;

    auto expiry_sv = token.substr(0, underscore);
    auto hash_sv   = token.substr(underscore + 1);

    int64_t expiry = 0;
    auto res = std::from_chars(expiry_sv.data(), expiry_sv.data() + expiry_sv.size(), expiry);
    if (res.ec != std::errc{}) return false;

    auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if (now > expiry) return false;

    uint64_t expected_hash = 0;
    res = std::from_chars(hash_sv.data(), hash_sv.data() + hash_sv.size(), expected_hash);
    if (res.ec != std::errc{}) return false;

    std::string key = filepath.string() + "|" + std::string(expiry_sv) + "|" + password_.value_or("");
    return djb2_hash(key) == expected_hash;
}

// ── Thumbnail endpoint ───────────────────────────────────────────────────────

http::Response WebDavHandler::handle_thumbnail(const http::Request& req) {
    std::string file_path;
    auto path_start = req.query.find("path=");
    if (path_start != std::string::npos) {
        file_path = req.query.substr(path_start + 5);
        auto amp = file_path.find('&');
        if (amp != std::string::npos) file_path.resize(amp);
        file_path = utils::url_decode(file_path);
    }

    if (file_path.empty()) {
        return error_response(400, "Bad Request — missing path parameter");
    }

    fs::path resolved = file_ops::resolve_path(root_dir_, file_path);
    if (resolved.empty() || !file_ops::exists(resolved)) {
        return error_response(404, "Not Found");
    }

    if (!check_auth(req, resolved)) {
        http::Response resp;
        resp.status_code = 401;
        resp.status_text = "Unauthorized";
        add_common_headers(resp);
        resp.set_header("WWW-Authenticate", "Basic realm=\"WebDAV\"");
        resp.set_content_length(0);
        return resp;
    }

    int size = 256;
    auto size_start = req.query.find("size=");
    if (size_start != std::string::npos) {
        std::string size_str = req.query.substr(size_start + 5);
        auto amp = size_str.find('&');
        if (amp != std::string::npos) size_str.resize(amp);
        if (!size_str.empty()) {
            int parsed = 0;
            auto res = std::from_chars(size_str.data(), size_str.data() + size_str.size(), parsed);
            if (res.ec == std::errc{} && parsed > 0 && parsed <= 1024) {
                size = parsed;
            }
        }
    }

    std::string thumb_data = thumbnail::generate(resolved, size);
    std::string mime(thumbnail::mime_type(thumb_data));

    http::Response resp;
    resp.status_code = 200;
    add_common_headers(resp);
    resp.set_content_type(mime);
    resp.set_content_length(thumb_data.size());
    resp.set_header("Cache-Control", "public, max-age=3600");
    resp.body = std::move(thumb_data);
    return resp;
}

// ── Main dispatch ────────────────────────────────────────────────────────────

http::Response WebDavHandler::handle(const http::Request& req) {
    // ── Thumbnail endpoint (before auth check — uses own token/auth logic) ─
    if (req.method == http::Method::GET && req.path == "/__thumb__") {
        return handle_thumbnail(req);
    }

    // ── Resolve path ──────────────────────────────────────────────────────
    fs::path resolved = file_ops::resolve_path(root_dir_, req.path);
    if (resolved.empty()) {
        return error_response(403, "Forbidden");
    }

    bool is_options = (req.method == http::Method::OPTIONS);

    // ── Auth check (skip for OPTIONS) ────────────────────────────────────
    if (!is_options && !check_auth(req, resolved)) {
        http::Response resp;
        resp.status_code = 401;
        resp.status_text = "Unauthorized";
        add_common_headers(resp);
        resp.set_header("WWW-Authenticate", "Basic realm=\"WebDAV\"");
        resp.set_content_type("text/html; charset=utf-8");
        std::string body = "<!DOCTYPE html><html><body><h1>401 Unauthorized</h1></body></html>";
        resp.set_content_length(body.size());
        add_security_headers(resp);
        resp.body = std::move(body);
        return resp;
    }

    switch (req.method) {
    case http::Method::OPTIONS:  return handle_options(req, resolved);
    case http::Method::GET:      return handle_get(req, resolved);
    case http::Method::HEAD:     return handle_head(req, resolved);
    case http::Method::PUT:      return handle_put(req, resolved);
    case http::Method::DELETE:   return handle_delete(req, resolved);
    case http::Method::MKCOL:    return handle_mkcol(req, resolved);
    case http::Method::PROPFIND: return handle_propfind(req, resolved);
    case http::Method::MOVE:     return handle_move(req, resolved);
    case http::Method::COPY:     return handle_copy(req, resolved);
    case http::Method::LOCK:
    case http::Method::UNLOCK:   return handle_lock_unlock(req, resolved);
    default:
        return error_response(501, "Not Implemented");
    }
}

http::Response WebDavHandler::handle_options(const http::Request& req, const fs::path& resolved) {
    (void)req; (void)resolved;
    http::Response resp;
    resp.status_code = 200;
    add_common_headers(resp);
    add_dav_header(resp);
    resp.set_content_length(0);
    return resp;
}

http::Response WebDavHandler::handle_get(const http::Request& req, const fs::path& resolved) {
    if (!file_ops::exists(resolved)) {
        return error_response(404, "Not Found");
    }

    // ── Directory → HTML listing ──────────────────────────────────────────
    if (file_ops::is_directory(resolved)) {
        std::string path = req.path;
        if (path.empty()) path = "/";

        std::string origin;
        auto host_hdr = req.header("Host");
        if (host_hdr) {
            origin = "http://" + std::string(*host_hdr);
        }

        // ── Generate media tokens for thumbnail <img> tags ──────────────
        std::unordered_map<std::string, std::string> tokens;
        if (username_ && password_) {
            auto entries = file_ops::list_directory(resolved);
            for (const auto& e : entries) {
                if (!e.is_directory && thumbnail::is_media_file(e.name)) {
                    fs::path full = resolved / e.name;
                    tokens[e.name] = generate_media_token(full);
                }
            }
        }
        const std::unordered_map<std::string, std::string>* token_ptr =
            tokens.empty() ? nullptr : &tokens;

        // ── ETag from directory mtime ──────────────────────────────────
        auto dir_mtime = file_ops::last_modified(resolved);
        auto dir_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            dir_mtime.time_since_epoch()).count();
        std::string etag = "\"" + std::to_string(dir_ns) + "-dir\"";

        auto inm = req.header("If-None-Match");
        if (inm && *inm == etag) {
            http::Response resp;
            resp.status_code = 304;
            add_common_headers(resp);
            resp.set_header("ETag", etag);
            resp.set_header("Cache-Control", "public, max-age=60");
            resp.set_content_length(0);
            return resp;
        }

        std::string html = html_dir::generate(path, resolved, origin, token_ptr);

        http::Response resp;
        resp.status_code = 200;
        add_common_headers(resp);
        add_security_headers(resp);
        resp.set_header("ETag", etag);
        resp.set_header("Cache-Control", "public, max-age=60");
        resp.set_content_type("text/html; charset=utf-8");
        resp.set_content_length(html.size());
        resp.body = std::move(html);
        return resp;
    }

    // ── Browser requesting a media file → serve player page ───────────────
    bool needs_player_page = (username_ && password_)
                          && is_browser_request(req)
                          && prefers_html(req)
                          && thumbnail::is_media_file(resolved.filename().string());
    if (needs_player_page) {
        bool has_mtoken = req.query.find("mtoken=") != std::string::npos;
        if (!has_mtoken) {
            return serve_media_player_page(req, resolved);
        }
    }

    // ── Regular file → sendfile (zero-copy) + Range support ───────────────
    uintmax_t fsize = file_ops::file_size(resolved);
    auto range = req.parse_range(fsize);
    auto last_mod = file_ops::last_modified(resolved);
    auto lm_dur = last_mod.time_since_epoch();
    auto lm_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(lm_dur).count();
    std::string etag = "\"" + std::to_string(lm_ns) + "-" + std::to_string(fsize) + "\"";

    // ── Conditional GET: If-None-Match / If-Modified-Since ──────────────
    auto inm = req.header("If-None-Match");
    if (inm && *inm == etag) {
        http::Response resp;
        resp.status_code = 304;
        add_common_headers(resp);
        resp.set_header("ETag", etag);
        resp.set_header("Cache-Control", "public, max-age=3600");
        resp.set_content_length(0);
        return resp;
    }

    http::Response resp;
    add_common_headers(resp);
    resp.set_header("Last-Modified", utils::rfc1123_time(last_mod));
    resp.set_header("ETag", etag);
    resp.set_header("Cache-Control", "public, max-age=3600");
    resp.set_content_type(utils::mime_type(resolved.string()));

    if (range && fsize > 0) {
        // 64 位偏移：>4 GiB 文件在 32 位平台上也能正确做 Range 请求
        uint64_t range_start = range->start;
        uint64_t range_end   = range->end.value_or(static_cast<uint64_t>(fsize) - 1);

        if (range_start >= fsize) {
            resp.status_code = 416;
            resp.set_header("Content-Range", "bytes */" + std::to_string(fsize));
            resp.set_content_length(0);
            return resp;
        }

        if (range_end >= fsize) range_end = static_cast<uint64_t>(fsize) - 1;
        uint64_t content_len = range_end - range_start + 1;

        resp.status_code = 206;
        resp.set_header("Content-Range",
            "bytes " + std::to_string(range_start) + "-" +
            std::to_string(range_end) + "/" + std::to_string(fsize));
        resp.set_content_length(content_len);

        if (content_len > 0) {
            resp.file_to_send = resolved.string();
            resp.file_offset = static_cast<off_t>(range_start);
        }
    } else {
        resp.status_code = 200;
        resp.set_content_length(static_cast<uint64_t>(fsize));
        if (fsize > 0) {
            resp.file_to_send = resolved.string();
        }
    }
    return resp;
}

http::Response WebDavHandler::handle_head(const http::Request& req, const fs::path& resolved) {
    http::Response resp = handle_get(req, resolved);
    resp.body.clear();
    resp.file_to_send.reset();
    return resp;
}

http::Response WebDavHandler::handle_put(const http::Request& req, const fs::path& resolved) {
    fs::path normalized = strip_trailing_slash(resolved);

    auto parent = normalized.parent_path();
    if (!file_ops::exists(parent)) {
        file_ops::create_directory(parent);
    }

    bool existed = file_ops::exists(normalized);

    if (is_locked(normalized)) {
        return error_response(423, "Locked — WebDAV LOCK held by a client");
    }

    auto cl = req.content_length();
    uint64_t body_size = cl.value_or(0);

    if (body_size <= STREAMING_PUT_THRESHOLD) {
        int lock_fd = -1;
        if (existed && file_ops::is_regular_file(normalized)) {
            lock_fd = file_ops::try_lock_exclusive(normalized);
            if (lock_fd == -1) {
                return error_response(423, "Locked — file is being read");
            }
        }
        // 磁盘空间预检
        if (!has_free_space(normalized, body_size)) {
            if (lock_fd >= 0) ::close(lock_fd);  // 防止 fd + flock 泄漏
            return error_response(507, "Insufficient Storage");
        }
        // 原子写：先写同目录临时文件再 rename，避免中断留下半截文件
        auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        fs::path tmp_path(normalized.string() + ".webdav-tmp." + std::to_string(getpid())
                          + "." + std::to_string(now_us));
        bool ok = file_ops::write_file(tmp_path, req.body);
        if (ok) ok = file_ops::rename(tmp_path, normalized);
        if (!ok) file_ops::remove(tmp_path);
        if (lock_fd >= 0) ::close(lock_fd);
        if (!ok) {
            return error_response(507, "Insufficient Storage");
        }
        http::Response resp;
        resp.status_code = existed ? 200 : 201;
        add_common_headers(resp);
        resp.set_content_length(0);
        return resp;
    }

    // ── Large body: stream to disk ────────────────────────────────────────
    // Open temp file alongside destination (unique per call via μs timestamp)
    auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::string tmp_suffix = ".webdav-tmp." + std::to_string(getpid())
                           + "." + std::to_string(now_us);
    fs::path tmp_path(normalized.string() + tmp_suffix);
    int lock_fd = -1;
    if (existed && file_ops::is_regular_file(normalized)) {
        lock_fd = file_ops::try_lock_exclusive(normalized);
        if (lock_fd == -1) {
            return error_response(423, "Locked — file is being read");
        }
    }

    // 磁盘空间预检：剩余不足直接拒绝，避免临时文件撑爆磁盘
    if (!has_free_space(normalized, body_size)) {
        if (lock_fd >= 0) ::close(lock_fd);
        return error_response(507, "Insufficient Storage");
    }

    int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        if (lock_fd >= 0) ::close(lock_fd);
        return error_response(507, "Insufficient Storage — cannot create temp file");
    }

    http::Response resp;
    resp.status_code = existed ? 200 : 201;
    add_common_headers(resp);
    resp.set_content_length(0);
    resp.body_output_fd = fd;
    resp.body_lock_fd = lock_fd;
    resp.body_expected = body_size;
    resp.body_output_path = normalized.string();  // rename tmp → this on success
    resp.body_tmp_path = tmp_path.string();       // temp file to rename from
    return resp;
}

http::Response WebDavHandler::handle_delete(const http::Request& req, const fs::path& resolved) {
    (void)req;
    if (!file_ops::exists(resolved)) {
        return error_response(404, "Not Found");
    }

    if (is_locked(resolved)) {
        return error_response(423, "Locked — WebDAV LOCK held by a client");
    }

    if (file_ops::is_regular_file(resolved)) {
        int lock_fd = file_ops::try_lock_exclusive(resolved);
        if (lock_fd == -1) {
            return error_response(423, "Locked — file is being read");
        }
        if (lock_fd >= 0) ::close(lock_fd);
    }

    bool ok = file_ops::is_directory(resolved)
                ? file_ops::remove_all(resolved)
                : file_ops::remove(resolved);

    if (!ok) {
        return error_response(500, "Internal Server Error");
    }

    http::Response resp;
    resp.status_code = 204;
    add_common_headers(resp);
    resp.set_content_length(0);
    return resp;
}

http::Response WebDavHandler::handle_mkcol(const http::Request& req, const fs::path& resolved) {
    (void)req;

    // Strip trailing slash(es) so parent_path() returns the real parent.
    // std::filesystem treats "foo/" as having an empty filename, so
    // parent_path() on "foo/" returns "foo" instead of the actual parent.
    fs::path normalized = strip_trailing_slash(resolved);

    if (file_ops::exists(normalized)) {
        return error_response(405, "Method Not Allowed");
    }

    auto parent = normalized.parent_path();
    if (!file_ops::exists(parent)) {
        return error_response(409, "Conflict — parent does not exist");
    }

    if (!file_ops::create_directory(normalized)) {
        return error_response(507, "Insufficient Storage");
    }

    http::Response resp;
    resp.status_code = 201;
    add_common_headers(resp);
    resp.set_content_length(0);
    return resp;
}

http::Response WebDavHandler::handle_propfind(const http::Request& req, const fs::path& resolved) {
    int depth = 0;
    std::string depth_str = req.depth();
    if (depth_str == "1") depth = 1;
    else if (depth_str == "infinity") depth = 1;  // 防 DoS：按 Depth:1 处理（RFC 4918 允许服务器限制深度）

    std::string xml = xml_utils::propfind_response("/", root_dir_, resolved, depth);

    http::Response resp;
    resp.status_code = 207;
    add_common_headers(resp);
    resp.set_content_type("application/xml; charset=utf-8");
    resp.set_content_length(xml.size());
    resp.body = std::move(xml);
    return resp;
}

// ── Destination 头解析 ───────────────────────────────────────────────────────

// 提取 Destination 中的 host 部分；相对路径（无 scheme）返回 nullopt
std::optional<std::string> WebDavHandler::parse_dest_host(std::string_view dest) {
    auto scheme_pos = dest.find("://");
    if (scheme_pos == std::string_view::npos) return std::nullopt;
    auto host_start = scheme_pos + 3;
    auto path_start = dest.find('/', host_start);
    std::string_view host = (path_start == std::string_view::npos)
        ? dest.substr(host_start)
        : dest.substr(host_start, path_start - host_start);
    if (host.empty()) return std::nullopt;
    return std::string(host);
}

// 从 Destination 提取纯路径（去掉 scheme://host 前缀）
std::string WebDavHandler::extract_dest_path(std::string_view dest) {
    auto scheme_pos = dest.find("://");
    if (scheme_pos == std::string_view::npos) return std::string(dest);
    auto path_start = dest.find('/', scheme_pos + 3);
    if (path_start != std::string_view::npos) {
        return std::string(dest.substr(path_start));
    }
    return "/";
}

http::Response WebDavHandler::handle_move(const http::Request& req, const fs::path& resolved) {
    auto dest_hdr = req.header("Destination");
    if (!dest_hdr) {
        return error_response(400, "Bad Request — missing Destination header");
    }

    std::string dest_str = std::string(*dest_hdr);

    // ── Host 校验：完整 URL 的目标主机必须与本服务器一致 ──────────────
    // （防止客户端拿本服务器当跳板往别的主机"移动"，或跨主机语义混乱）
    if (auto dest_host = parse_dest_host(dest_str)) {
        auto req_host = req.header("Host");
        if (!req_host || !utils::iequals(*req_host, *dest_host)) {
            return error_response(502, "Bad Gateway — Destination host mismatch");
        }
    }

    std::string dest_path = utils::url_decode(extract_dest_path(dest_str));

    fs::path dest_resolved = file_ops::resolve_path(root_dir_, dest_path);
    if (dest_resolved.empty()) {
        return error_response(403, "Forbidden");
    }
    dest_resolved = strip_trailing_slash(dest_resolved);

    if (is_locked(dest_resolved)) {
        return error_response(423, "Locked — destination is locked");
    }

    if (!file_ops::exists(resolved)) {        return error_response(404, "Not Found");
    }

    if (is_locked(resolved)) {
        return error_response(423, "Locked — WebDAV LOCK held by a client");
    }

    if (file_ops::is_regular_file(resolved)) {
        int lock_fd = file_ops::try_lock_exclusive(resolved);
        if (lock_fd == -1) {
            return error_response(423, "Locked — file is being read");
        }
        if (lock_fd >= 0) ::close(lock_fd);
    }

    auto overwrite = req.header("Overwrite");
    bool allow_overwrite = !overwrite || *overwrite != "F";

    bool dest_existed = file_ops::exists(dest_resolved);
    if (dest_existed && !allow_overwrite) {
        return error_response(412, "Precondition Failed");
    }

    if (dest_existed && file_ops::is_regular_file(dest_resolved)) {
        int lock_fd = file_ops::try_lock_exclusive(dest_resolved);
        if (lock_fd == -1) {
            return error_response(423, "Locked — destination file is being read");
        }
        if (lock_fd >= 0) ::close(lock_fd);
    }

    auto dest_parent = dest_resolved.parent_path();
    if (!file_ops::exists(dest_parent)) {
        file_ops::create_directory(dest_parent);
    }

    if (!file_ops::rename(resolved, dest_resolved)) {
        return error_response(500, "Internal Server Error");
    }

    // RFC 4918 §9.9.5：目标操作前已存在（覆盖）→ 204；新建 → 201。
    // 必须在 rename 之前记录 dest_existed —— rename 后源已消失、目标必在，
    // 事后检查会永远得到错误的状态码。
    http::Response resp;
    resp.status_code = dest_existed ? 204 : 201;
    add_common_headers(resp);
    resp.set_content_length(0);
    return resp;
}

http::Response WebDavHandler::handle_copy(const http::Request& req, const fs::path& resolved) {
    auto dest_hdr = req.header("Destination");
    if (!dest_hdr) {
        return error_response(400, "Bad Request — missing Destination header");
    }

    std::string dest_str = std::string(*dest_hdr);

    // ── Host 校验：完整 URL 的目标主机必须与本服务器一致 ──────────────
    if (auto dest_host = parse_dest_host(dest_str)) {
        auto req_host = req.header("Host");
        if (!req_host || !utils::iequals(*req_host, *dest_host)) {
            return error_response(502, "Bad Gateway — Destination host mismatch");
        }
    }

    std::string dest_path = utils::url_decode(extract_dest_path(dest_str));

    fs::path dest_resolved = file_ops::resolve_path(root_dir_, dest_path);
    if (dest_resolved.empty()) {
        return error_response(403, "Forbidden");
    }
    dest_resolved = strip_trailing_slash(dest_resolved);

    if (!file_ops::exists(resolved)) {
        return error_response(404, "Not Found");
    }

    if (is_locked(resolved)) {
        return error_response(423, "Locked — WebDAV LOCK held by a client");
    }

    auto overwrite = req.header("Overwrite");
    bool allow_overwrite = !overwrite || *overwrite != "F";

    bool dest_existed = file_ops::exists(dest_resolved);
    if (dest_existed && !allow_overwrite) {
        return error_response(412, "Precondition Failed");
    }

    auto dest_parent = dest_resolved.parent_path();
    if (!file_ops::exists(dest_parent)) {
        file_ops::create_directory(dest_parent);
    }

    if (!file_ops::copy(resolved, dest_resolved)) {
        return error_response(500, "Internal Server Error");
    }

    // RFC 4918 §9.8.3：目标操作前已存在（覆盖）→ 204；新建 → 201。
    // 必须在 copy 之前记录 dest_existed —— copy 后目标必在，事后检查
    // 会永远得到 204。
    http::Response resp;
    resp.status_code = dest_existed ? 204 : 201;
    add_common_headers(resp);
    resp.set_content_length(0);
    return resp;
}

void WebDavHandler::purge_expired_locks_locked() const {
    int64_t now = unix_now_sec();
    for (auto it = locks_.begin(); it != locks_.end(); ) {
        if (it->second.expiry_sec < now) it = locks_.erase(it);
        else ++it;
    }
}

bool WebDavHandler::is_locked(const fs::path& path) const {
    std::lock_guard<std::mutex> lg(locks_mutex_);
    purge_expired_locks_locked();
    auto it = locks_.find(path.string());
    if (it == locks_.end()) return false;
    return it->second.expiry_sec >= unix_now_sec();
}

http::Response WebDavHandler::handle_lock_unlock(const http::Request& req, const fs::path& resolved) {
    std::string key = resolved.string();

    if (req.method == http::Method::LOCK) {
        // ── 解析 Timeout 头（Second-N / Infinite），上限 24h 防滥用 ────
        int64_t timeout_sec = 3600;
        if (auto timeout_hdr = req.header("Timeout")) {
            auto second_pos = timeout_hdr->find("Second-");
            if (second_pos != std::string_view::npos) {
                int64_t parsed = 0;
                auto res = std::from_chars(timeout_hdr->data() + second_pos + 7,
                                           timeout_hdr->data() + timeout_hdr->size(), parsed);
                if (res.ec == std::errc{} && parsed > 0) {
                    timeout_sec = parsed;
                    if (timeout_sec > 86400) timeout_sec = 86400;
                }
            }
        }

        int64_t now = unix_now_sec();
        std::string lock_token;
        {
            std::lock_guard<std::mutex> lg(locks_mutex_);
            purge_expired_locks_locked();

            // ── 冲突检测：已存在未过期锁 → 423（原实现直接覆盖，会破坏锁语义）──
            auto it = locks_.find(key);
            if (it != locks_.end() && it->second.expiry_sec >= now) {
                return error_response(423, "Locked — resource already locked by another client");
            }

            lock_token = "urn:uuid:webdav-lock-" +
                std::to_string(now) + "-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
            locks_[key] = LockInfo{lock_token, now + timeout_sec};
        }

        std::string body =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
            "<D:prop xmlns:D=\"DAV:\">\r\n"
            "  <D:lockdiscovery>\r\n"
            "    <D:activelock>\r\n"
            "      <D:locktype><D:write/></D:locktype>\r\n"
            "      <D:lockscope><D:exclusive/></D:lockscope>\r\n"
            "      <D:depth>infinity</D:depth>\r\n"
            "      <D:locktoken><D:href>" + lock_token + "</D:href></D:locktoken>\r\n"
            "      <D:timeout>Second-" + std::to_string(timeout_sec) + "</D:timeout>\r\n"
            "    </D:activelock>\r\n"
            "  </D:lockdiscovery>\r\n"
            "</D:prop>\r\n";

        http::Response resp;
        resp.status_code = 200;
        add_common_headers(resp);
        resp.set_header("Lock-Token", "<" + lock_token + ">");
        resp.set_content_type("application/xml; charset=utf-8");
        resp.set_content_length(body.size());
        resp.body = std::move(body);
        return resp;
    }

    auto lock_hdr = req.header("Lock-Token");
    if (!lock_hdr) {
        return error_response(400, "Bad Request — missing Lock-Token header");
    }
    std::string supplied = std::string(*lock_hdr);
    if (supplied.size() >= 2 && supplied.front() == '<' && supplied.back() == '>') {
        supplied = supplied.substr(1, supplied.size() - 2);
    }

    bool removed = false;
    {
        std::lock_guard<std::mutex> lg(locks_mutex_);
        purge_expired_locks_locked();
        auto it = locks_.find(key);
        if (it != locks_.end() && it->second.token == supplied) {
            locks_.erase(it);
            removed = true;
        }
    }

    if (!removed) {
        return error_response(409, "Conflict — lock token does not match");
    }

    http::Response resp;
    resp.status_code = 204;
    add_common_headers(resp);
    resp.set_content_length(0);
    return resp;
}
