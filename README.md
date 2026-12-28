# WebDAV 服务器

一个用 C++20 编写的轻量级、零依赖 WebDAV 服务器。  
支持通过 WebDAV 协议共享文件，并能用任意浏览器浏览目录。

## 功能特性

- **完整 WebDAV 支持** — GET、HEAD、PUT、DELETE、MKCOL、PROPFIND、MOVE、COPY、LOCK、UNLOCK、OPTIONS
- **HTTP Basic 认证** — 通过命令行参数可选启用用户名/密码
- **浏览器友好** — 自动识别浏览器请求，返回带样式的 HTML 目录列表
- **媒体网格视图** — 视频/音频文件以缩略图卡片形式展示在响应式 CSS 网格中
- **缩略图生成** — 通过 ffmpeg 自动提取视频首帧 / 音频封面（带缓存）
- **媒体播放器** — 点击任意视频/音频文件，打开全屏 HTML5 播放器页面
- **咨询式文件锁** — 防止对流式传输中的文件执行 PUT/DELETE/MOVE
- **零外部依赖** — 仅需 C++20 标准库和 POSIX socket（ffmpeg 为可选）
- **路径穿越防护** — 请求无法逃出服务根目录
- **高并发** — io_uring 事件循环 + SO_REUSEPORT 多 worker + 异步文件流式传输
- **Range 请求（HTTP 206）** — 视频、音频可拖动进度条，支持断点续传
- **体积小巧** — ARM64 二进制仅约 229 KB

## 快速开始

```bash
# 以 9000 端口服务当前目录（无认证）
webdav-server

# 服务指定目录
webdav-server -d /srv/files -p 8080

# 启用认证（面向公网时推荐）
webdav-server -u alice -w mypassword

# 浏览器访问
http://localhost:9000/

# 挂载为远程磁盘（Linux）
sudo mount -t davfs http://localhost:9000 /mnt/webdav

# 挂载为远程磁盘（macOS Finder）
# Finder → 前往 → 连接服务器 → http://localhost:9000
```

## 使用方法

```
用法: webdav-server [选项]

选项:
  -d, --dir <路径>      要服务的目录（默认：当前目录）
  -p, --port <端口>     监听端口（默认：9000）
  -u, --user <用户名>   HTTP Basic 认证用户名
  -w, --pass <密码>     HTTP Basic 认证密码
  --no-browser          禁用浏览器友好的 HTML 目录列表
  -h, --help            显示帮助

注意：--user 和 --pass 必须同时使用。要么都提供，要么都不提供。
```

## 浏览器目录列表

通过浏览器访问时，目录会以带样式的 HTML 页面展示，分为两个区域：

### 🎬 媒体网格
视频和音频文件（`.mp4`、`.mkv`、`.avi`、`.mov`、`.webm`、`.mp3`、
`.flac`、`.ogg`、`.wav`、`.aac`、`.m4a`、`.opus`、`.wma`）以缩略图卡片
形式展示在响应式 CSS 网格中。每张卡片包含：

- **缩略图** — 通过 ffmpeg 提取（视频取第 2 秒画面，音频取内嵌封面），
  失败时回退为媒体类型 SVG 图标
- **VIDEO / AUDIO 徽标** — 一眼识别媒体类型
- **文件名** 和 **大小**

点击任意卡片即可打开内置的 HTML5 媒体播放器。

### 📂 文件与文件夹表格
目录和非媒体文件以传统表格展示（可按名称、大小、修改日期排序）。

## 缩略图与媒体播放器

### 自动缩略图

系统安装 ffmpeg 后，服务器会自动为媒体文件生成缩略图：

| 文件类型 | 缩略图来源 |
|---------|-----------|
| 视频（`.mp4`、`.mkv`、`.avi`、`.mov`、`.webm`、`.ogv`） | 第 2 秒画面 |
| 音频（`.mp3`、`.flac`、`.ogg`、`.opus`、`.wav`、`.aac`、`.m4a`、`.wma`） | 内嵌封面 |

缩略图缓存在 `~/.cache/webdav-thumbnails/`（以文件路径 + mtime 为键），
通过内部 `/__thumb__` 端点提供。每个文件只生成一次，直到文件被修改。

> 注意：旧版本缓存于 `/tmp/webdav-thumbnails/`（重启即丢），
> 新版本已改为用户目录下的持久化缓存，并在启动时自动清理 7 天前的过期条目。

如果未安装 ffmpeg，媒体卡片会回退为内联 SVG 图标（视频为蓝色播放按钮，音频为红色录制圆点）。

### HTML5 媒体播放器

在网格中点击媒体文件，会打开深色主题的全屏播放器页面，包含
`<video>` 或 `<audio>` 元素和「返回目录」链接。

```
GET /__thumb__?path=<url-编码的路径>&size=<像素>
```

- `path` — 相对于服务根目录的 URL 编码文件路径
- `size` — 最大边长（像素，默认 256，范围 1–1024）
- 返回：JPEG 图片（有 ffmpeg 时）或 SVG 图标（回退）
- 响应头：`Cache-Control: public, max-age=3600`

## 文件锁

服务器使用 POSIX 咨询锁（`flock`）防止并发读写冲突：

- **读取（GET/HEAD）**：流式传输期间对文件持有共享锁
  （128 KiB 读→发循环）。传输完成或客户端断开后自动释放。
- **写入（PUT）/ 删除（DELETE）/ 移动（MOVE）**：修改文件前尝试获取
  排他锁。若文件正在被流式传输，请求返回 **HTTP 423 Locked**。

这确保了一个用户正在观看的视频不会被另一个用户意外覆盖或删除。

## 认证

服务器支持 HTTP Basic 认证。提供 `--user` 和 `--pass` 后，
每个请求都必须携带有效的 `Authorization` 头。浏览器会自动弹出登录框。

```bash
# 启用认证启动
webdav-server -u admin -w secret123

# 浏览器访问 → 弹出用户名密码输入框
http://localhost:9000/

# curl 带认证
curl -u admin:secret123 http://localhost:9000/

# WebDAV 挂载带认证（davfs2）
sudo mount -t davfs http://localhost:9000 /mnt/webdav -o username=admin,password=secret123
```

如果不提供 `--user` / `--pass`，服务器将以无认证方式运行（对所有人开放）。

启用认证后，浏览器访问媒体文件时，播放器页面会在媒体 URL 中嵌入
一个短期有效的 token，使 `<video>`/`<audio>` 元素无需重新发送
Authorization 头即可流式播放。

## 从源码构建

### 前置依赖

- **CMake** ≥ 3.16
- **GCC** ≥ 11 或 **Clang** ≥ 14（需要 C++20 支持）
- **ffmpeg**（可选）— 用于视频/音频缩略图生成

```bash
# 检查工具链版本
cmake --version
g++ --version

# 可选：安装 ffmpeg 用于缩略图
sudo apt install ffmpeg
```

### 构建与安装

```bash
# 克隆仓库
git clone https://github.com/example/webdav-server.git
cd webdav-server

# 配置
cmake -B build -DCMAKE_BUILD_TYPE=Release

# 构建
cmake --build build -j$(nproc)

# 安装到 ~/.local/bin（默认）
cmake --install build --prefix ~/.local

# 或安装到系统
sudo cmake --install build --prefix /usr/local
```

### 干净构建

```bash
rm -rf build
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

### 交叉编译（32 位 ARM / 其他开发板）

项目原生支持 **armv7（armhf，32 位）**、**aarch64（64 位）**、**x86_64**、
**riscv64** 等架构。交叉编译时 CMake 会自动把目标编译器传给 vendor 的
liburing（`CC/AR/RANLIB` 环境变量），无需手动干预。

```bash
# 32 位 ARM（armhf，如树莓派 2/3、RK3288、老 NAS）
sudo apt install g++-arm-linux-gnueabihf

cmake -B build-armhf -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=arm-linux-gnueabihf-gcc \
  -DCMAKE_CXX_COMPILER=arm-linux-gnueabihf-g++ \
  -DCMAKE_SYSTEM_PROCESSOR=armv7l        # 可选，帮助 CMake 识别目标

cmake --build build-armhf -j$(nproc)

# 64 位 ARM（RK3566/3568、RK3588、树莓派 4/5、orangepi…）
cmake -B build-arm64 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
  -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++

cmake --build build-arm64 -j$(nproc)
```

**平台注意事项**

| 项目 | 说明 |
|---|---|
| **CPU 调优** | aarch64 默认 `-mcpu=cortex-a55`（RK3566/3568）。RK3588（A76 大核）可 `-DWEBDAV_CPU_TUNE="-mcpu=cortex-a76"` 覆盖；非 aarch64 自动禁用 |
| **大文件** | 已启用 `_FILE_OFFSET_BITS=64`，32 位平台 `off_t` 也是 64 位；Range/Content-Length/流式偏移全部 `uint64_t`，>4 GiB 文件在 32 位板也能正确处理 |
| **内核要求** | io_uring 需要 **内核 ≥ 5.1**。老内核（4.x）无法运行本服务器。内核 < 6.0 时自动降级（去掉 `DEFER_TASKRUN/SINGLE_ISSUER`），功能不变仅少部分性能优化 |
| **内存占用** | 每个连接约 384 KiB（3×128 KiB buffer），连接池 64 个/worker ≈ 24 MiB/worker。512 MiB 内存的板子建议 worker 数 ≤ 4（默认即 `硬件线程数`，小内存板可 `taskset` 限制） |
| **liburing 架构** | armv7 走 generic syscall（glibc `syscall()`），aarch64/x86_64/riscv64 用内联 syscall，均为官方支持路径 |
| **LTO** | 自动使用带交叉前缀的 `gcc-ar`（如 `arm-linux-gnueabihf-gcc-ar`）；找不到时自动禁用 LTO，保证任何工具链都能编译 |

## WebDAV 客户端示例

### curl

```bash
# 无认证
curl -X PROPFIND -H "Depth: 1" http://localhost:9000/

# 带认证
curl -u user:pass -X PROPFIND -H "Depth: 1" http://localhost:9000/

# 上传文件
curl -X PUT -d "Hello World" http://localhost:9000/hello.txt

# 下载文件
curl http://localhost:9000/hello.txt

# 创建目录
curl -X MKCOL http://localhost:9000/newdir

# 移动 / 重命名
curl -X MOVE \
  -H "Destination: http://localhost:9000/renamed.txt" \
  http://localhost:9000/hello.txt

# 删除
curl -X DELETE http://localhost:9000/renamed.txt
```

### cadaver（Linux）

```bash
sudo apt install cadaver
cadaver http://localhost:9000/
```

## 项目结构

```
webdav-server/
├── CMakeLists.txt
├── LICENSE                   # GNU GPLv3 协议全文
├── README.md
├── .gitignore
├── third_party/
│   └── liburing/             # 内置 io_uring 库（MIT / LGPL-2.1 双许可）
└── src/
    ├── main.cpp                # 入口点 + CLI + 信号处理
    ├── server.h / server.cpp   # io_uring 事件循环 + SO_REUSEPORT 多 worker
    ├── http_parser.h / .cpp    # HTTP 请求解析器 & 响应构建器
    ├── webdav_handler.h / .cpp # WebDAV 协议逻辑 + 认证 + 缩略图端点
    ├── file_ops.h / .cpp       # 文件系统操作 + 咨询式文件锁
    ├── thumbnail.h / .cpp      # ffmpeg 缩略图生成 + SVG 回退
    ├── xml_utils.h / .cpp      # PROPFIND XML 多状态响应
    ├── html_dir.h / .cpp       # 浏览器 HTML 目录列表（网格 + 表格）
    └── utils.h / .cpp          # URL 编解码、MIME 类型、base64、时间格式化
```

## 许可证

本项目基于 **GNU 通用公共许可证第 3 版（GNU GPLv3）** 发布，采用
「GPL-3.0-or-later」，即第 3 版或（由你选择的）任何更高版本。

```
Copyright (C) 2026  webdav-server contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <https://www.gnu.org/licenses/>.
```

完整协议文本见仓库根目录的 [`LICENSE`](LICENSE) 文件。

### 这意味着什么

- ✅ 你可以自由使用、修改、分发本项目，包括商业用途
- ✅ 分发时必须提供完整源代码，并保留相同的 GPLv3 许可
- ✅ 你的修改版本也必须以 GPLv3 开源
- ❌ 不能把本项目（或其衍生作品）闭源后作为专有软件发布

> 注意：本项目静态链接了第三方库 **liburing**（位于 `third_party/liburing`），
> 该库采用 MIT / LGPL-2.1 双许可，与 GPLv3 兼容。详见
> `third_party/liburing/COPYING` 与 `third_party/liburing/LICENSE`。
