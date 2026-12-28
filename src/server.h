// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 webdav-server contributors
//
// This file is part of webdav-server, free software distributed under the GNU
// General Public License version 3 or later, WITHOUT ANY WARRANTY.  See the
// LICENSE file in the project root for the full license text.

#pragma once

#include "webdav_handler.h"
#include <filesystem>
#include <string>
#include <atomic>
#include <optional>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

class Server {
public:
    Server(const fs::path& root_dir, int port = 9000, bool allow_browser = true,
          std::optional<std::string> username = std::nullopt,
          std::optional<std::string> password = std::nullopt);
    ~Server();

    // Run the server event loop (blocks until shutdown).
    // Returns false if the server could not start (listen or io_uring failure).
    bool run();
    void shutdown();
    int port() const { return port_; }

    static constexpr size_t FILE_BUF_SIZE  = 131072;  // 128 KiB file streaming buffer
    // 128 KiB so a memory-path PUT (body <= STREAMING_PUT_THRESHOLD = 64 KiB,
    // plus headers) can be fully received in READING_REQUEST without hitting
    // BUF_SIZE and getting the connection killed mid-upload.
    static constexpr size_t READ_BUF_SIZE  = 131072;
    static constexpr unsigned POOL_BLOCK   = 64;

private:
    int port_;
    WebDavHandler handler_;
    std::atomic<bool> running_{true};
    unsigned num_workers_;
    std::atomic<unsigned> workers_ready_{0};  // 成功初始化 io_uring 的 worker 数
    std::vector<int> listen_fds_;
    std::vector<std::jthread> workers_;

    enum class State {
        READING_REQUEST, RECEIVING_BODY, OPENING_FILE,
        SENDING_HEADERS, SENDING_FILE_READ, SENDING_FILE_SEND, CLOSING,
    };

    struct Connection {
        int fd = -1;
        State state = State::READING_REQUEST;
        bool keep_alive = true;
        bool recv_has_timeout = false;

        http::Parser parser;
        char read_buf[READ_BUF_SIZE];
        char put_buf[READ_BUF_SIZE];   // dedicated async-write buffer (decoupled from read_buf)
        size_t read_offset = 0;
        size_t parsed_offset = 0;   // bytes already handed to parser

        std::string response_data;
        size_t send_offset = 0;

        int file_fd = -1;
        std::string file_path;
        off_t file_off = 0;
        uint64_t file_remaining = 0;   // 64 位：>4GiB 文件在 32 位平台也能流式传输
        char send_buf[FILE_BUF_SIZE];
        size_t send_buf_len = 0;
        size_t send_buf_off = 0;

        int output_fd = -1;
        int lock_fd = -1;
        std::string output_final_path;
        std::string output_tmp_path;
        uint64_t body_expected = 0;
        uint64_t body_received = 0;
        bool existed_before_put = false;
        bool put_write_pending = false;
        size_t put_write_size = 0;

        // Free list for object pool
        Connection* pool_next = nullptr;
    };

    void worker_loop(unsigned worker_id, int listen_fd);
    static void set_socket_options(int fd);
    static std::string build_response_string(int code, bool keep_alive);
};
