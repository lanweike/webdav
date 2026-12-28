// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 webdav-server contributors
//
// This file is part of webdav-server, free software distributed under the GNU
// General Public License version 3 or later, WITHOUT ANY WARRANTY.  See the
// LICENSE file in the project root for the full license text.

#include "server.h"
#include "http_parser.h"
#include "thumbnail.h"
#include "file_ops.h"
#include "utils.h"
#include <iostream>
#include <cstring>
#include <cerrno>

#include <sys/socket.h>
#include <sys/resource.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include <liburing.h>
#pragma GCC diagnostic pop

static constexpr unsigned RING_ENTRIES     = 512;
static constexpr unsigned IDLE_TIMEOUT_SEC = 30;
static constexpr int      SVR_TCP_KEEPIDLE  = 60;
static constexpr int      SVR_TCP_KEEPINTVL = 10;
static constexpr int      SVR_TCP_KEEPCNT   = 3;
static constexpr size_t   STREAM_THRESHOLD = 65536;
static constexpr size_t   BUF_SIZE         = Server::READ_BUF_SIZE;
static constexpr size_t   FILE_BUF_SIZE    = Server::FILE_BUF_SIZE;

static constexpr uintptr_t TAG_ACCEPT  = 1;
static constexpr uintptr_t TAG_TIMEOUT = 2;  // conn | TAG_TIMEOUT
static constexpr uintptr_t TAG_POLL    = 4;  // conn | TAG_POLL

static thread_local time_t tls_cached_epoch = 0;
static thread_local char   tls_cached_date[40];

static std::string_view get_cached_date() {
    time_t now = time(nullptr);
    if (now != tls_cached_epoch) {
        tls_cached_epoch = now;
        struct tm tm_buf;
        gmtime_r(&now, &tm_buf);
        static const char* days[]   = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
        static const char* months[] = {"Jan","Feb","Mar","Apr","May","Jun",
                                       "Jul","Aug","Sep","Oct","Nov","Dec"};
        int n = snprintf(tls_cached_date, sizeof(tls_cached_date),
                         "%s, %02d %s %04d %02d:%02d:%02d GMT",
                         days[tm_buf.tm_wday], tm_buf.tm_mday, months[tm_buf.tm_mon],
                         tm_buf.tm_year + 1900, tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
        tls_cached_date[static_cast<size_t>(n)] = '\0';
    }
    return std::string_view(tls_cached_date);
}

Server::Server(const fs::path& root_dir, int port, bool allow_browser,
              std::optional<std::string> username,
              std::optional<std::string> password)
    : port_(port)
    , handler_(root_dir, allow_browser, std::move(username), std::move(password))
    , num_workers_(std::thread::hardware_concurrency())
{
    if (num_workers_ < 1) num_workers_ = 4;
    std::cout << "[INFO] " << num_workers_ << " workers, io_uring "
              << "(DEFER_TASKRUN + SO_REUSEPORT + async openat + pool + read/send streaming)" << std::endl;
    thumbnail::init();
}

Server::~Server() { shutdown(); }

void Server::shutdown() {
    // Workers poll running_ via io_uring_wait_cqe_timeout and exit on their own.
    // listen fds are closed exactly once in run() after join (avoid double-close).
    running_.store(false);
}

static thread_local struct io_uring* tls_ring = nullptr;

static void uring_async_close(int fd) {
    if (fd < 0) return;
    if (!tls_ring) { ::close(fd); return; }
    struct io_uring_sqe* sqe = io_uring_get_sqe(tls_ring);
    if (!sqe) { ::close(fd); return; }
    io_uring_prep_close(sqe, fd);
    sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
}

void Server::set_socket_options(int fd) {
    struct timeval tv{30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int opt = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &opt, sizeof(opt));
    int idle = SVR_TCP_KEEPIDLE, intvl = SVR_TCP_KEEPINTVL, cnt = SVR_TCP_KEEPCNT;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE,  &idle,  sizeof(idle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT,   &cnt,   sizeof(cnt));
}

std::string Server::build_response_string(int code, bool keep_alive) {
    const char* st   = http::status_message(code);
    auto        d    = get_cached_date();
    const char* conn = keep_alive ? "keep-alive" : "close";
    std::string r; r.reserve(200);
    r = "HTTP/1.1 "; r += std::to_string(code); r += " "; r += st;
    r += "\r\nServer: WebDAV-Server/1.7\r\nDate: ";
    r.append(d.data(), d.size());
    r += "\r\nAccept-Ranges: bytes\r\nConnection: "; r += conn;
    r += "\r\nContent-Length: 0\r\n\r\n";
    return r;
}

static int create_listen_socket(int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) { ::close(fd); return -1; }
    if (::listen(fd, SOMAXCONN) < 0) { ::close(fd); return -1; }
    return fd;
}

void Server::worker_loop(unsigned worker_id, int listen_fd) {
    {
        cpu_set_t cs; CPU_ZERO(&cs);
        unsigned nc = std::thread::hardware_concurrency();
        if (nc == 0) nc = 4;
        CPU_SET(worker_id % nc, &cs);
        pthread_setaffinity_np(pthread_self(), sizeof(cs), &cs);
    }

    struct io_uring ring;
    struct io_uring_params params = {};
    params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;

    int ret = io_uring_queue_init_params(RING_ENTRIES, &ring, &params);
    if (ret < 0 && ret == -EINVAL) {
        // 老内核（DEFER_TASKRUN 需 ≥6.0，SINGLE_ISSUER 需 ≥5.19）不支持这些
        // flag —— 32 位开发板（树莓派 2/3、老 NAS 等）常见 4.x/5.x 内核。
        // 降级重试基本模式，保证服务能跑起来（只是少一点性能优化）。
        struct io_uring_params fallback = {};
        ret = io_uring_queue_init_params(RING_ENTRIES, &ring, &fallback);
        if (ret >= 0) {
            std::cout << "[W" << worker_id << "] io_uring: 内核较老，降级为基本模式"
                      << "（无 DEFER_TASKRUN/SINGLE_ISSUER）" << std::endl;
        }
    }
    tls_ring = &ring;
    if (ret < 0) {
        std::cerr << "[W" << worker_id << "] uring: " << std::strerror(-ret) << std::endl;
        return;
    }
    workers_ready_.fetch_add(1, std::memory_order_relaxed);

    // ── Connection pool ────────────────────────────────────────────────
    static thread_local Connection* tls_pool = nullptr;
    auto pool_alloc = [&]() -> Connection* {
        Connection* r;
        if (tls_pool) { r = tls_pool; tls_pool = r->pool_next; r = new (r) Connection; }
        else { auto* b = new Connection[POOL_BLOCK]; for (unsigned i = 1; i < POOL_BLOCK; i++) { b[i].pool_next = tls_pool; tls_pool = &b[i]; } r = &b[0]; }
        return r;
    };
    auto pool_free = [&](Connection* c) { c->pool_next = tls_pool; tls_pool = c; };

    // ── 延迟回收队列：kill 后等待 in-flight CQE 处理完再放回池 ──────────
    std::vector<std::pair<Connection*, std::chrono::steady_clock::time_point>> pending_free;

    // ── kill_conn / reset_conn ─────────────────────────────────────────
    auto kill_conn = [&](Connection* c) {
        if (c->fd < 0) return;  // 已 kill，防重复回收
        uring_async_close(c->fd);         c->fd = -1;
        uring_async_close(c->file_fd);    c->file_fd = -1;
        uring_async_close(c->output_fd);  c->output_fd = -1;
        uring_async_close(c->lock_fd);    c->lock_fd = -1;
        if (!c->output_tmp_path.empty()) { ::unlink(c->output_tmp_path.c_str()); c->output_tmp_path.clear(); }
        pending_free.emplace_back(c, std::chrono::steady_clock::now());  // 延迟回收，等 in-flight CQE 处理完
    };

    auto reset_conn = [&](Connection* c) {
        c->state = State::READING_REQUEST;
        c->read_offset = 0; c->parsed_offset = 0; c->parser.reset();
        c->response_data.clear(); c->send_offset = 0;
        c->keep_alive = true; c->recv_has_timeout = false;
        uring_async_close(c->file_fd);    c->file_fd = -1;
        c->file_remaining = 0; c->file_path.clear();
        c->send_buf_len = 0; c->send_buf_off = 0;
        uring_async_close(c->output_fd);  c->output_fd = -1;
        uring_async_close(c->lock_fd);    c->lock_fd = -1;
        c->body_expected = 0; c->body_received = 0;
        c->put_write_pending = false; c->put_write_size = 0;
        c->output_tmp_path.clear(); c->output_final_path.clear();
    };

    auto cleanup_rb = [&](Connection* c) {
        uring_async_close(c->output_fd); c->output_fd = -1;
        if (!c->output_tmp_path.empty()) ::unlink(c->output_tmp_path.c_str());
        kill_conn(c);
    };

    // ── Submission helpers ─────────────────────────────────────────────
    auto get_sqe = [&]() { return io_uring_get_sqe(&ring); };

    // recv + linked idle timeout
    auto submit_recv_to = [&](Connection* c) -> bool {
        struct io_uring_sqe* s1 = get_sqe(), *s2 = get_sqe();
        if (!s1) return false;
        if (!s2) { // no second slot → plain recv
            io_uring_prep_recv(s1, c->fd, c->read_buf + c->read_offset,
                               BUF_SIZE - c->read_offset, 0);
            io_uring_sqe_set_data(s1, c);
            c->recv_has_timeout = false;
            return true;
        }
        io_uring_prep_recv(s1, c->fd, c->read_buf + c->read_offset,
                           BUF_SIZE - c->read_offset, 0);
        io_uring_sqe_set_data(s1, c);
        s1->flags |= IOSQE_IO_LINK;
        struct __kernel_timespec ts = {.tv_sec = IDLE_TIMEOUT_SEC, .tv_nsec = 0};
        io_uring_prep_link_timeout(s2, &ts, 0);
        io_uring_sqe_set_data(s2,
            reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(c) | TAG_TIMEOUT));
        c->recv_has_timeout = true;
        return true;
    };

    // File streaming: read(file) → send(socket), poll(POLLOUT) on EAGAIN.
    auto submit_file_read = [&](Connection* c) -> bool {
        size_t len = c->file_remaining;
        if (len > FILE_BUF_SIZE) len = FILE_BUF_SIZE;
        struct io_uring_sqe* s = get_sqe();
        if (!s) return false;
        io_uring_prep_read(s, c->file_fd, c->send_buf,
                           static_cast<unsigned>(len), static_cast<__u64>(c->file_off));
        io_uring_sqe_set_data(s, c);
        return true;
    };

    auto submit_file_send = [&](Connection* c) -> bool {
        size_t len = c->send_buf_len - c->send_buf_off;
        struct io_uring_sqe* s = get_sqe();
        if (!s) return false;
        io_uring_prep_send(s, c->fd, c->send_buf + c->send_buf_off, len, MSG_NOSIGNAL);
        io_uring_sqe_set_data(s, c);
        return true;
    };

    auto submit_file_wait = [&](Connection* c) -> bool {
        struct io_uring_sqe* s = get_sqe();
        if (!s) return false;
        io_uring_prep_poll_add(s, c->fd, POLLOUT);
        io_uring_sqe_set_data(s,
            reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(c) | TAG_POLL));
        return true;
    };

    // ── 解析 read_buf 中已缓冲的数据并派发请求 ──────────────────────────
    // 用于：1) READING_REQUEST 的 recv 完成；2) keep-alive 下 leftover 里
    // 已有下一个请求（HTTP pipelining），无需再等 recv 即可处理。
    auto dispatch_parsed = [&](Connection* c) -> void {
        std::string_view data(c->read_buf + c->parsed_offset,
                              c->read_offset - c->parsed_offset);
        c->parsed_offset = c->read_offset;
        if (!c->parser.parse(data, STREAM_THRESHOLD)) {
            // 请求行/头超限（恶意客户端）→ 立即断开，避免占住连接继续 recv
            if (c->parser.too_large()) { kill_conn(c); return; }
            if (c->read_offset >= BUF_SIZE) { kill_conn(c); return; }
            struct io_uring_sqe* s = get_sqe();
            if (s) { io_uring_prep_recv(s, c->fd, c->read_buf + c->read_offset, BUF_SIZE - c->read_offset, 0); io_uring_sqe_set_data(s, c); }
            else kill_conn(c);
            return;
        }
        const auto& req = c->parser.request();

        // ── 流式 PUT：body 太大，转入 RECEIVING_BODY 写磁盘 ──────────
        if (req.body_truncated && req.method == http::Method::PUT) {
            http::Response resp = handler_.handle(req);
            if (resp.body_output_fd >= 0) {
                c->state = State::RECEIVING_BODY;
                c->output_fd = resp.body_output_fd;
                c->output_final_path = std::move(resp.body_output_path);
                c->output_tmp_path   = std::move(resp.body_tmp_path);
                c->lock_fd = resp.body_lock_fd;
                c->body_expected  = resp.body_expected;
                c->body_received  = 0;
                c->existed_before_put = (resp.status_code == 200);
                c->put_write_pending  = false;

                std::string_view lv = c->parser.leftover();
                if (!lv.empty()) {
                    // 同步写 leftover，只写 body 剩余部分（多余字节是下一个请求，丢弃）
                    size_t avail = lv.size();
                    uint64_t needed = c->body_expected;
                    size_t to_write = (avail < needed) ? avail : static_cast<size_t>(needed);
                    size_t off = 0;
                    while (off < to_write) {
                        ssize_t w = ::write(c->output_fd, lv.data() + off, to_write - off);
                        if (w < 0) {
                            if (errno == EINTR) continue;
                            cleanup_rb(c);
                            break;
                        }
                        off += static_cast<size_t>(w);
                    }
                    if (c->fd < 0) return;
                    c->body_received = to_write;
                    if (c->body_received >= c->body_expected) {
                        uring_async_close(c->output_fd); c->output_fd = -1;
                        uring_async_close(c->lock_fd); c->lock_fd = -1;
                        if (!c->output_tmp_path.empty() && !c->output_final_path.empty())
                            ::rename(c->output_tmp_path.c_str(), c->output_final_path.c_str());
                        c->output_tmp_path.clear(); c->output_final_path.clear();
                        c->keep_alive = false;  // PUT 完成后关闭连接，避免管道化多余数据污染
                        c->response_data = build_response_string(c->existed_before_put ? 200 : 201, c->keep_alive);
                        c->state = State::SENDING_HEADERS;
                        struct io_uring_sqe* s = get_sqe();
                        if (s) { io_uring_prep_send(s, c->fd, c->response_data.data(), c->response_data.size(), MSG_NOSIGNAL); io_uring_sqe_set_data(s, c); }
                        else kill_conn(c);
                        return;
                    }
                    c->read_offset = 0;
                    c->parsed_offset = 0;
                    { struct io_uring_sqe* s = get_sqe(); if (s) { io_uring_prep_recv(s, c->fd, c->read_buf, BUF_SIZE, 0); io_uring_sqe_set_data(s, c); } else cleanup_rb(c); }
                    return;
                }
                c->read_offset = 0;
                c->parsed_offset = 0;
                { struct io_uring_sqe* s = get_sqe(); if (s) { io_uring_prep_recv(s, c->fd, c->read_buf, BUF_SIZE, 0); io_uring_sqe_set_data(s, c); } else cleanup_rb(c); }
                return;
            }
            // body_output_fd < 0（如 507/423）→ 正常发送该响应
        }

        // ── 构建并发送响应（原 send_resp 逻辑）────────────────────
        http::Response resp = handler_.handle(req);
        auto ch = req.header("Connection");
        if (ch && utils::iequals(*ch, "close")) { c->keep_alive = false; resp.set_header("Connection", "close"); }
        else { resp.set_header("Connection", "keep-alive"); }
        if (resp.file_to_send) {
            c->file_path = std::move(*resp.file_to_send);
            c->file_off  = resp.file_offset;
            c->file_remaining = resp.content_length_opt().value_or(0);
            c->response_data = resp.to_string();
            struct io_uring_sqe* s = get_sqe();
            if (s) { io_uring_prep_openat(s, AT_FDCWD, c->file_path.c_str(), O_RDONLY, 0); io_uring_sqe_set_data(s, c); c->state = State::OPENING_FILE; return; }
            // fallback sync
            c->file_fd = ::open(c->file_path.c_str(), O_RDONLY);
            if (c->file_fd < 0) { kill_conn(c); return; }
            file_ops::lock_shared_nb(c->file_fd);
        }
        c->response_data = resp.to_string();
        c->send_offset = 0;
        c->state = State::SENDING_HEADERS;
        struct io_uring_sqe* s = get_sqe();
        if (s) { io_uring_prep_send(s, c->fd, c->response_data.data(), c->response_data.size(), MSG_NOSIGNAL); io_uring_sqe_set_data(s, c); }
        else kill_conn(c);
    };

    // ── keep-alive 下处理下一个请求 ─────────────────────────────────────
    // 若 leftover 有数据（HTTP pipelining：客户端一次发多个请求）直接解析，
    // 无需再等 recv；否则提交新 recv。修复原实现丢弃 leftover 的问题。
    auto handle_keepalive_next = [&](Connection* c) -> void {
        std::string_view leftover = c->parser.leftover();
        if (!leftover.empty()) {
            // reset() 会清掉 parser 内部 buffer_（leftover 指向它），先拷贝
            std::string lv(leftover);
            reset_conn(c);
            if (lv.size() > BUF_SIZE) { kill_conn(c); return; }  // 防御：单缓冲放不下
            std::memcpy(c->read_buf, lv.data(), lv.size());
            c->read_offset = lv.size();
            c->parsed_offset = 0;
            dispatch_parsed(c);
        } else {
            reset_conn(c);
            if (!submit_recv_to(c)) kill_conn(c);
        }
    };

    // ── Kick off multishot accept ─────────────────────────────────────
    {
        struct io_uring_sqe* s = get_sqe();
        if (s) {
            io_uring_prep_multishot_accept(s, listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            io_uring_sqe_set_data(s, reinterpret_cast<void*>(TAG_ACCEPT));
            io_uring_submit(&ring);
        }
    }

    while (running_) {
        // 回收超过 1 秒的延迟释放连接（in-flight CQE 早已处理完）
        {
            auto now = std::chrono::steady_clock::now();
            for (auto it = pending_free.begin(); it != pending_free.end(); ) {
                if (now - it->second > std::chrono::seconds(1)) {
                    pool_free(it->first);
                    it = pending_free.erase(it);
                } else ++it;
            }
        }
        struct io_uring_cqe* cqe;
        struct __kernel_timespec poll_ts = {.tv_sec = 0, .tv_nsec = 200000000};
        ret = io_uring_wait_cqe_timeout(&ring, &cqe, &poll_ts);
        if (ret == -ETIME) continue;  // idle tick → re-check running_ for clean shutdown
        if (ret < 0) {
            if (ret == -EINTR) continue;
            break;
        }

        uintptr_t ud = reinterpret_cast<uintptr_t>(io_uring_cqe_get_data(cqe));
        int      res = cqe->res;
        unsigned flg = cqe->flags;

        // ── Linked timeout CQE ───────────────────────────────────────
        if (ud & TAG_TIMEOUT) {
            auto* c = reinterpret_cast<Connection*>(ud & ~TAG_TIMEOUT);
            c->recv_has_timeout = false;
            if (res == -ETIME && c->state == State::READING_REQUEST) kill_conn(c);
            goto done;
        }

        // ── POLLOUT wait CQE (file streaming backpressure) ───────────
        if (ud & TAG_POLL) {
            auto* pc = reinterpret_cast<Connection*>(ud & ~TAG_POLL);
            if (res <= 0 || (res & (POLLERR | POLLHUP)) || !(res & POLLOUT)) {
                kill_conn(pc);
            } else {
                pc->state = State::SENDING_FILE_SEND;
                if (!submit_file_send(pc)) kill_conn(pc);
            }
            goto done;
        }

        // ── Multishot accept CQE ────────────────────────────────────
        if (ud == TAG_ACCEPT) {
            if (res >= 0) {
                set_socket_options(res);
                auto* c = pool_alloc();
                c->fd = res;
                struct io_uring_sqe* s = get_sqe();
                if (s) { io_uring_prep_recv(s, c->fd, c->read_buf, BUF_SIZE, 0); io_uring_sqe_set_data(s, c); }
                else kill_conn(c);
            }
            if (!(flg & IORING_CQE_F_MORE)) {
                struct io_uring_sqe* s = get_sqe();
                if (s) { io_uring_prep_multishot_accept(s, listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC); io_uring_sqe_set_data(s, reinterpret_cast<void*>(TAG_ACCEPT)); }
            }
            goto done;
        }

        if (ud == 0) goto done;

        {
        auto* c = reinterpret_cast<Connection*>(ud);
        if (c->fd < 0) goto done;  // 已 kill 连接的陈旧 CQE，忽略

        switch (c->state) {

        case State::READING_REQUEST: {
            if (res <= 0) { kill_conn(c); break; }
            c->recv_has_timeout = false;
            c->read_offset += static_cast<size_t>(res);
            __sync_synchronize();  // ARM 弱内存序：确保 recv DMA 写入 read_buf 对 CPU 可见
            // Parser keeps its own accumulating buffer_; feed it ONLY the new
            // bytes（解析 + 派发逻辑见 dispatch_parsed）
            dispatch_parsed(c);
            break;
        }

        case State::OPENING_FILE: {
            if (res < 0) {
                // open 失败（TOCTOU：响应构建后文件被删/权限变化）。
                // 原逻辑仍发 200 + Content-Length:N 但 0 字节 body → 客户端挂起等 body。
                // 改为发送 404 + Content-Length:0，并清掉 file 状态。
                c->file_remaining = 0;
                c->response_data = build_response_string(404, c->keep_alive);
                c->state = State::SENDING_HEADERS;
                struct io_uring_sqe* s = get_sqe();
                if (s) { io_uring_prep_send(s, c->fd, c->response_data.data(), c->response_data.size(), MSG_NOSIGNAL); io_uring_sqe_set_data(s, c); }
                else kill_conn(c);
                break;
            }
            c->file_fd = res;
            file_ops::lock_shared_nb(c->file_fd);
            c->state = State::SENDING_HEADERS;
            struct io_uring_sqe* s = get_sqe();
            if (s) { io_uring_prep_send(s, c->fd, c->response_data.data(), c->response_data.size(), MSG_NOSIGNAL); io_uring_sqe_set_data(s, c); }
            else kill_conn(c);
            break;
        }

        case State::RECEIVING_BODY: {
            // io_uring recv + 同步 write：所有 CQE 都是 recv 完成
            if (res <= 0) { cleanup_rb(c); break; }
            {
                size_t avail = static_cast<size_t>(res);
                uint64_t needed = (c->body_expected > c->body_received) ? (c->body_expected - c->body_received) : 0;
                size_t to_write = (avail < needed) ? avail : static_cast<size_t>(needed);  // 只写 body 剩余部分
                __sync_synchronize();  // ARM 弱内存序：确保 recv DMA 写入 read_buf 对 CPU 可见（必须在读 read_buf 之前！）
                memcpy(c->put_buf, c->read_buf, to_write);
                size_t off = 0;
                while (off < to_write) {
                    ssize_t w = ::write(c->output_fd, c->put_buf + off, to_write - off);
                    if (w < 0) { if (errno == EINTR) continue; cleanup_rb(c); break; }
                    off += static_cast<size_t>(w);
                }
                if (c->fd < 0) break;
                c->body_received += to_write;
                if (c->body_received >= c->body_expected) {
                    uring_async_close(c->output_fd); c->output_fd = -1;
                    uring_async_close(c->lock_fd); c->lock_fd = -1;
                    if (!c->output_tmp_path.empty() && !c->output_final_path.empty())
                        ::rename(c->output_tmp_path.c_str(), c->output_final_path.c_str());
                    c->output_tmp_path.clear(); c->output_final_path.clear();
                    c->keep_alive = false;
                    c->response_data = build_response_string(c->existed_before_put ? 200 : 201, c->keep_alive);
                    c->state = State::SENDING_HEADERS;
                    struct io_uring_sqe* s = get_sqe();
                    if (s) { io_uring_prep_send(s, c->fd, c->response_data.data(), c->response_data.size(), MSG_NOSIGNAL); io_uring_sqe_set_data(s, c); }
                    else kill_conn(c);
                    break;
                }
                c->read_offset = 0;
                { struct io_uring_sqe* s = get_sqe(); if (s) { io_uring_prep_recv(s, c->fd, c->read_buf, BUF_SIZE, 0); io_uring_sqe_set_data(s, c); } else cleanup_rb(c); }
                break;
            }
            break;
        }

        case State::SENDING_HEADERS: {
            if (res <= 0) { kill_conn(c); break; }
            c->send_offset += static_cast<size_t>(res);
            if (c->send_offset < c->response_data.size()) {
                size_t len = c->response_data.size() - c->send_offset;
                struct io_uring_sqe* s = get_sqe();
                if (s) { io_uring_prep_send(s, c->fd, c->response_data.data() + c->send_offset, len, MSG_NOSIGNAL); io_uring_sqe_set_data(s, c); }
                else kill_conn(c);
                break;
            }
            if (c->file_fd >= 0 && c->file_remaining > 0) {
                c->state = State::SENDING_FILE_READ;
                if (!submit_file_read(c)) kill_conn(c);
            } else if (c->keep_alive) {
                handle_keepalive_next(c);
            } else { kill_conn(c); }
            break;
        }

        case State::SENDING_FILE_READ: {
            if (res <= 0) { kill_conn(c); break; }  // read error or unexpected EOF
            size_t n = static_cast<size_t>(res);
            c->file_off += static_cast<off_t>(n);
            c->file_remaining -= n;
            c->send_buf_len = n;
            c->send_buf_off = 0;
            c->state = State::SENDING_FILE_SEND;
            if (!submit_file_send(c)) kill_conn(c);
            break;
        }

        case State::SENDING_FILE_SEND: {
            if (res == -EAGAIN || res == -ENOBUFS || res == -EINTR) {
                // Send buffer full → wait for writability, then resend the
                // remainder of send_buf. This is the only correct backpressure
                // handling for a non-blocking socket.
                if (!submit_file_wait(c)) kill_conn(c);
                break;
            }
            if (res <= 0) { kill_conn(c); break; }
            c->send_buf_off += static_cast<size_t>(res);
            if (c->send_buf_off < c->send_buf_len) {
                if (!submit_file_send(c)) kill_conn(c);
            } else if (c->file_remaining > 0) {
                c->state = State::SENDING_FILE_READ;
                if (!submit_file_read(c)) kill_conn(c);
            } else {
                uring_async_close(c->file_fd); c->file_fd = -1;
                if (c->keep_alive) {
                    handle_keepalive_next(c);
                } else kill_conn(c);
            }
            break;
        }

        case State::CLOSING:
            kill_conn(c);
            break;
        }
        }

done:
        io_uring_cqe_seen(&ring, cqe);
        io_uring_submit(&ring);
    }

    tls_ring = nullptr;
    io_uring_queue_exit(&ring);
}

bool Server::run() {
    {
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
            rl.rlim_cur = rl.rlim_max;
            if (setrlimit(RLIMIT_NOFILE, &rl) != 0) { rl.rlim_cur = 65536; setrlimit(RLIMIT_NOFILE, &rl); }
            std::cout << "[INFO] FD limit " << rl.rlim_cur << std::endl;
        }
    }

    listen_fds_.reserve(num_workers_);
    for (unsigned i = 0; i < num_workers_; ++i) {
        int fd = create_listen_socket(port_);
        if (fd < 0) {
            std::cerr << "[ERROR] listen " << i << ": " << std::strerror(errno) << std::endl;
            for (int f : listen_fds_) ::close(f);
            listen_fds_.clear(); return false;
        }
        listen_fds_.push_back(fd);
    }

    std::cout << "[INFO] http://0.0.0.0:" << port_ << " — " << handler_.root_dir() << std::endl;
    std::cout << "[INFO] SO_REUSEPORT ×" << num_workers_ << " | keepalive " << SVR_TCP_KEEPIDLE
              << "/" << SVR_TCP_KEEPINTVL << "/" << SVR_TCP_KEEPCNT << " | idle " << IDLE_TIMEOUT_SEC << "s" << std::endl;

    workers_.reserve(num_workers_);
    for (unsigned i = 0; i < num_workers_; ++i)
        workers_.emplace_back([this, i, fd = listen_fds_[i]] { worker_loop(i, fd); });
    for (auto& t : workers_) if (t.joinable()) t.join();
    workers_.clear();

    for (int fd : listen_fds_) if (fd >= 0) ::close(fd);
    listen_fds_.clear();

    // 所有 worker 都没能初始化 io_uring（如内核太老连基本模式都不支持）
    // → 服务实际没起来，必须明确报错并返回失败，而不是静默"Server stopped"。
    if (workers_ready_.load(std::memory_order_relaxed) == 0) {
        std::cerr << "[ERROR] 所有 worker 均无法初始化 io_uring，服务未启动。"
                  << "内核需 ≥5.1（io_uring 支持）。" << std::endl;
        return false;
    }
    std::cout << "[INFO] Server stopped." << std::endl;
    return true;
}
