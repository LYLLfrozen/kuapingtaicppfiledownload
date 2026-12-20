# Lantern Transfer

Lantern 是一个早期的 C++20 局域网文件传输程序，提供中文图形界面。界面自行绘制；SDL3 负责跨平台窗口、输入和基础绘图，SDL_ttf 负责文字渲染；界面逻辑、TCP 文件传输和协议由本项目实现，不使用 Qt。Windows 版本以 GUI 子系统启动，不会额外弹出命令行窗口。

## 当前功能

- 通过 IPv4 TCP 在可信任的局域网内发送文件。
- 启动后自动监听 TCP `45987` 端口，macOS 将文件保存到 `~/received`，其他平台保存到工作目录下的 `received`。
- 使用 256 KiB 缓冲区流式传输，显示已传大小、总大小、百分比及实时速度，完成后显示平均速度。支持空文件，并避免覆盖同名文件。
- 传输完成后才将临时文件改为正式文件；中断的传输会清理临时文件。
- 接收端绑定所有网络接口。首次运行时请允许防火墙开放 TCP `45987`。
- 当前版本没有加密或发送者身份验证，请只在可信任的网络中使用。

## Windows 编译

需要 CMake 3.24+、Git 和支持 C++20 的编译器。首次 CMake 配置时会获取 SDL3、SDL_ttf 和 FreeType。程序使用系统中文字体：Windows 使用微软雅黑/黑体，macOS 使用苹方，Linux 使用 Noto Sans CJK、文泉驿或文鼎明体；若系统没有这些字体，程序会提示安装中文字体。

```powershell
cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_CXX_COMPILER=g++
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

使用 Visual Studio 时，可以省略 `-G "MinGW Makefiles"`。

## macOS 和 Linux 编译

安装 CMake、Git 和支持 C++20 的编译器。SDL3 可能还需要系统窗口后端的开发依赖（例如 macOS 的 Xcode Command Line Tools，或 Linux 对应的 X11/Wayland 开发库）。

```sh
cmake -S . -B build
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

传输核心在 macOS/Linux 使用 BSD sockets，在 Windows 使用 Winsock。桌面平台共用同一套 CMake 项目和界面源码。macOS 编译完成后可双击 `build/Lantern.app` 启动。

## 使用方法

1. 在两台电脑上运行 Lantern。接收端会监听 TCP `45987`。
2. 在接收端操作系统中找到本机的局域网 IPv4 地址。
3. 在本机输入对方的 IPv4 地址和端口。点击输入框后按 `Ctrl+A` 可全选替换。
4. **上传**。点击“浏览”选择文件，或输入本地路径，确认大小后点击“上传”。对方无需开启共享即可接收。
5. **下载**。对方可点击“共享文件”或“共享文件夹”，多次选择会追加。你点击“获取远端文件”，即可查看文件名、类型（按扩展名显示）及大小，使用滚轮或翻页按钮浏览，点击对应行的“下载”。
6. 上传和下载均保存到接收方的 `received` 目录。遇到重名文件会自动加序号。左侧进度栏显示本机发起的任务，右侧显示对方发起的任务。

浏览和下载需要双方使用支持共享的新版。**每次启动默认共享接收目录**（macOS 为 `~/received`），点击“接收目录：开”可在本次运行中关闭自动共享。“取消共享”会同时关闭自动共享和所有手动共享。文件夹递归展开为单个文件，子目录以“ - ”连接，下载时保存为单个文件，不重建目录结构。目录扫描跳过点号开头的文件和目录、符号链接以及 .part 文件，最多列出 4096 个文件。取消共享或退出程序会清空列表，取消共享不会中断已开始的传输。文件有变化时，请重新获取列表。

**仅限可信网络使用。** 任何能连接到监听端口的人都能上传文件、查看并下载已共享的文件。当前没有身份验证或传输加密。

## Android 和 iOS

共享传输代码和 SDL 界面没有使用桌面专有 API，但 Android/iOS 的应用打包、系统文件提供器集成、签名和设备测试尚未完成。因此当前项目尚不能宣称已经支持或验证移动端构建。
