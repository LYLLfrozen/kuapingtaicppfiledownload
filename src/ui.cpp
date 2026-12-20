#include "lantern/transfer.hpp"
#include "lantern/ui.hpp"

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace lantern {
namespace {

enum class Field {
    address,
    port,
    file
};

struct AppState {
    std::mutex mutex;
    std::string address;
    std::string port = std::to_string(default_port);
    std::string file;
    std::string status = "正在启动接收服务...";
    std::uint64_t progress_done = 0;
    std::uint64_t progress_total = 0;
    Field active_field = Field::address;
    bool select_all = false;
    std::atomic<bool> sending = false;
};

constexpr SDL_FRect address_box{54.0F, 300.0F, 400.0F, 42.0F};
constexpr SDL_FRect port_box{470.0F, 300.0F, 150.0F, 42.0F};
constexpr SDL_FRect file_box{54.0F, 382.0F, 650.0F, 42.0F};
constexpr SDL_FRect browse_button{720.0F, 382.0F, 176.0F, 42.0F};
constexpr SDL_FRect send_button{54.0F, 458.0F, 170.0F, 48.0F};

void set_color(SDL_Renderer* renderer, SDL_Color color) {
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
}

void fill_rect(SDL_Renderer* renderer, SDL_FRect rect, SDL_Color color) {
    set_color(renderer, color);
    SDL_RenderFillRect(renderer, &rect);
}

class TextRenderer {
public:
    TextRenderer(SDL_Renderer* renderer, TTF_Font* font) : renderer_(renderer), font_(font) {}

    ~TextRenderer() {
        clear();
    }

    void draw(float x, float y, const std::string& text,
              SDL_Color color = {220, 229, 239, 255}) {
        if (text.empty()) {
            return;
        }
        std::string key = text;
        key.push_back('\0');
        key.push_back(static_cast<char>(color.r));
        key.push_back(static_cast<char>(color.g));
        key.push_back(static_cast<char>(color.b));
        key.push_back(static_cast<char>(color.a));

        auto item = textures_.find(key);
        if (item == textures_.end()) {
            if (textures_.size() >= 512) {
                clear();
            }
            SDL_Surface* surface = TTF_RenderText_Blended(font_, text.c_str(), 0, color);
            if (surface == nullptr) {
                return;
            }
            SDL_Texture* texture = SDL_CreateTextureFromSurface(renderer_, surface);
            const SDL_FRect destination{0.0F, 0.0F,
                                        static_cast<float>(surface->w),
                                        static_cast<float>(surface->h)};
            SDL_DestroySurface(surface);
            if (texture == nullptr) {
                return;
            }
            item = textures_.emplace(std::move(key), CachedTexture{texture, destination.w,
                                                                  destination.h}).first;
        }

        const SDL_FRect destination{x, y, item->second.width, item->second.height};
        SDL_RenderTexture(renderer_, item->second.texture, nullptr, &destination);
    }

    void release_textures() {
        clear();
    }

private:
    struct CachedTexture {
        SDL_Texture* texture;
        float width;
        float height;
    };

    void clear() {
        for (const auto& [key, cached] : textures_) {
            static_cast<void>(key);
            SDL_DestroyTexture(cached.texture);
        }
        textures_.clear();
    }

    SDL_Renderer* renderer_;
    TTF_Font* font_;
    std::unordered_map<std::string, CachedTexture> textures_;
};

TTF_Font* open_ui_font() {
#ifdef _WIN32
    const std::vector<std::filesystem::path> candidates{
        R"(C:\Windows\Fonts\msyh.ttc)",
        R"(C:\Windows\Fonts\simhei.ttf)"};
#elif defined(__APPLE__)
    const std::vector<std::filesystem::path> candidates{
        "/System/Library/Fonts/PingFang.ttc",
        "/System/Library/Fonts/STHeiti Light.ttc"};
#else
    const std::vector<std::filesystem::path> candidates{
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/usr/share/fonts/truetype/arphic/ukai.ttc"};
#endif

    for (const auto& path : candidates) {
        if (std::filesystem::exists(path)) {
            if (TTF_Font* font = TTF_OpenFont(path.string().c_str(), 17.0F)) {
                return font;
            }
        }
    }
    return nullptr;
}

std::string field_value(AppState& state, Field field) {
    std::lock_guard lock(state.mutex);
    switch (field) {
    case Field::address:
        return state.address;
    case Field::port:
        return state.port;
    case Field::file:
        return state.file;
    }
    return {};
}

void set_status(AppState& state, const std::string& value) {
    std::lock_guard lock(state.mutex);
    state.status = value;
}

void set_progress(AppState& state, std::uint64_t done, std::uint64_t total) {
    std::lock_guard lock(state.mutex);
    state.progress_done = done;
    state.progress_total = total;
}

std::string truncate_utf8(std::string value, std::size_t max_bytes) {
    if (value.size() <= max_bytes) {
        return value;
    }
    auto length = max_bytes - 3;
    while (length > 0 &&
           (static_cast<unsigned char>(value[length]) & 0xC0) == 0x80) {
        --length;
    }
    value.resize(length);
    value += "...";
    return value;
}

void draw_field(SDL_Renderer* renderer, TextRenderer& text, AppState& state,
                Field field, const SDL_FRect& bounds) {
    const auto focused = state.active_field == field;
    const auto selected = focused && state.select_all;
    fill_rect(renderer, bounds, focused ? SDL_Color{30, 45, 62, 255}
                                        : SDL_Color{21, 31, 44, 255});
    if (selected) {
        fill_rect(renderer, {bounds.x + 7.0F, bounds.y + 5.0F,
                             bounds.w - 14.0F, bounds.h - 10.0F},
                  {42, 75, 105, 255});
    }
    SDL_FRect border = bounds;
    set_color(renderer, focused ? SDL_Color{64, 170, 239, 255}
                                : SDL_Color{56, 70, 87, 255});
    SDL_RenderRect(renderer, &border);

    auto value = field_value(state, field);
    if (value.size() > 72) {
        auto start = value.size() - 72;
        while (start < value.size() &&
               (static_cast<unsigned char>(value[start]) & 0xC0) == 0x80) {
            ++start;
        }
        value.erase(0, start);
    }
    text.draw(bounds.x + 10.0F, bounds.y + 12.0F,
              value.empty()
                  ? (field == Field::file
                         ? "选择文件，或直接输入文件路径……"
                         : field == Field::address ? "请输入接收方 IPv4 地址" : "")
                  : value,
              value.empty() ? SDL_Color{119, 137, 156, 255}
                            : SDL_Color{235, 241, 247, 255});
}

void render(SDL_Renderer* renderer, TextRenderer& text, AppState& state) {
    fill_rect(renderer, {0.0F, 0.0F, 960.0F, 620.0F}, {13, 20, 29, 255});
    text.draw(36.0F, 30.0F, "灯笼 · 局域网文件传输", {110, 199, 255, 255});
    text.draw(36.0F, 58.0F, "无需服务器，轻松传输局域网文件", {150, 166, 184, 255});

    fill_rect(renderer, {36.0F, 112.0F, 888.0F, 104.0F}, {22, 32, 45, 255});
    text.draw(54.0F, 128.0F, "接收文件", {110, 199, 255, 255});
    std::string status;
    {
        std::lock_guard lock(state.mutex);
        status = state.status;
    }
    text.draw(54.0F, 157.0F, truncate_utf8(status, 96));
#ifdef __APPLE__
    constexpr auto receive_hint = "接收文件保存至 ~/received。请告知发送方本机局域网 IPv4 地址。";
#else
    constexpr auto receive_hint = "接收文件保存至 ./received。请告知发送方本机局域网 IPv4 地址。";
#endif
    text.draw(54.0F, 185.0F, receive_hint,
              {150, 166, 184, 255});

    fill_rect(renderer, {36.0F, 232.0F, 888.0F, 330.0F}, {22, 32, 45, 255});
    text.draw(54.0F, 249.0F, "发送文件", {110, 199, 255, 255});
    text.draw(54.0F, 278.0F, "接收方 IPv4 地址");
    text.draw(470.0F, 278.0F, "端口");
    text.draw(650.0F, 278.0F, "可修改；Ctrl+A 全选替换", {150, 166, 184, 255});
    draw_field(renderer, text, state, Field::address, address_box);
    draw_field(renderer, text, state, Field::port, port_box);
    text.draw(54.0F, 361.0F, "待发送文件");
    draw_field(renderer, text, state, Field::file, file_box);

    fill_rect(renderer, browse_button, {42, 57, 75, 255});
    text.draw(browse_button.x + 60.0F, browse_button.y + 11.0F, "浏览");
    fill_rect(renderer, send_button, {19, 122, 191, 255});
    text.draw(send_button.x + 60.0F, send_button.y + 15.0F, "发送");

    std::uint64_t done = 0;
    std::uint64_t total = 0;
    bool sending = false;
    {
        std::lock_guard lock(state.mutex);
        done = state.progress_done;
        total = state.progress_total;
        status = state.status;
    }
    sending = state.sending.load();
    const float fraction = total == 0 ? 0.0F :
        std::min(1.0F, static_cast<float>(done) / static_cast<float>(total));
    fill_rect(renderer, {250.0F, 473.0F, 630.0F, 16.0F}, {37, 49, 64, 255});
    fill_rect(renderer, {250.0F, 473.0F, 630.0F * fraction, 16.0F},
              {38, 178, 133, 255});
    text.draw(250.0F, 501.0F,
              truncate_utf8(sending ? status : (status.empty() ? "就绪" : status), 96),
              {173, 189, 205, 255});

    text.draw(36.0F, 584.0F,
              "提示：请允许防火墙开放 TCP 45987；仅在可信任的局域网内使用。",
              {119, 137, 156, 255});
}

bool contains(const SDL_FRect& rect, float x, float y) {
    return x >= rect.x && x <= rect.x + rect.w &&
           y >= rect.y && y <= rect.y + rect.h;
}

std::string& active_value(AppState& state) {
    switch (state.active_field) {
    case Field::address:
        return state.address;
    case Field::port:
        return state.port;
    case Field::file:
        return state.file;
    }
    return state.file;
}

void remove_last_utf8_character(std::string& value) {
    if (value.empty()) {
        return;
    }
    std::size_t start = value.size() - 1;
    while (start > 0 &&
           (static_cast<unsigned char>(value[start]) & 0xC0) == 0x80) {
        --start;
    }
    value.erase(start);
}

void on_file_selected(void* userdata, const char* const* filelist, int) {
    std::unique_ptr<std::shared_ptr<AppState>> state_holder(
        static_cast<std::shared_ptr<AppState>*>(userdata));
    auto& state = **state_holder;
    std::lock_guard lock(state.mutex);
    if (filelist == nullptr) {
        state.status = std::string("文件选择失败：") + SDL_GetError();
        return;
    }
    if (filelist[0] != nullptr) {
        state.file = filelist[0];
    }
}

void begin_send(AppState& state, std::jthread& sender) {
    if (state.sending.exchange(true)) {
        set_status(state, "当前已有文件正在发送。");
        return;
    }

    std::string address;
    std::string port_text;
    std::string file;
    {
        std::lock_guard lock(state.mutex);
        address = state.address;
        port_text = state.port;
        file = state.file;
        state.progress_done = 0;
        state.progress_total = 0;
    }
    unsigned long port_value = 0;
    try {
        std::size_t parsed = 0;
        port_value = std::stoul(port_text, &parsed);
        if (parsed != port_text.size() || port_value == 0 || port_value > 65535) {
            throw std::invalid_argument("port");
        }
    } catch (const std::exception&) {
        state.sending = false;
        set_status(state, "端口号必须在 1 到 65535 之间。");
        return;
    }
    if (file.empty()) {
        state.sending = false;
        set_status(state, "请先选择要发送的文件。");
        return;
    }
    if (address.empty()) {
        state.sending = false;
        set_status(state, "请输入接收方 IPv4 地址。");
        return;
    }

    set_status(state, "正在连接接收方……");
    sender = std::jthread([&state, address = std::move(address),
                           port = static_cast<std::uint16_t>(port_value),
                           file = path_from_utf8(file)](std::stop_token stop) {
        try {
            send_file(address, port, file, stop,
                      [&state](std::uint64_t done, std::uint64_t total) {
                          set_progress(state, done, total);
                      },
                      [&state](const std::string& message) {
                          set_status(state, message);
                      });
        } catch (const std::exception& error) {
            set_status(state, std::string("发送失败：") + error.what());
        }
        state.sending = false;
    });
}

} // namespace

int run_app() {
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "启动失败",
                                 (std::string("无法初始化图形界面：") + SDL_GetError()).c_str(),
                                 nullptr);
        return 1;
    }

    if (!TTF_Init()) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "启动失败",
                                 (std::string("无法初始化中文字体渲染：") + SDL_GetError()).c_str(),
                                 nullptr);
        SDL_Quit();
        return 1;
    }

    TTF_Font* font = open_ui_font();
    if (font == nullptr) {
        SDL_ShowSimpleMessageBox(
            SDL_MESSAGEBOX_ERROR, "缺少中文字体",
            "未找到系统中文字体。请安装中文字体（推荐 Noto Sans CJK），然后重新启动。",
            nullptr);
        TTF_Quit();
        SDL_Quit();
        return 1;
    }

    SDL_Window* window = SDL_CreateWindow("灯笼 - 局域网文件传输", 960, 620, 0);
    if (window == nullptr) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "启动失败",
                                 (std::string("无法创建程序窗口：") + SDL_GetError()).c_str(),
                                 nullptr);
        TTF_CloseFont(font);
        TTF_Quit();
        SDL_Quit();
        return 1;
    }
    SDL_Renderer* renderer = SDL_CreateRenderer(window, nullptr);
    if (renderer == nullptr) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "启动失败",
                                 (std::string("无法创建图形渲染器：") + SDL_GetError()).c_str(),
                                 window);
        SDL_DestroyWindow(window);
        TTF_CloseFont(font);
        TTF_Quit();
        SDL_Quit();
        return 1;
    }

    TextRenderer text(renderer, font);
    auto state = std::make_shared<AppState>();
    SDL_StartTextInput(window);
    std::jthread receiver([state](std::stop_token stop) {
        try {
            std::filesystem::path directory = "received";
#ifdef __APPLE__
            const char* home = SDL_GetUserFolder(SDL_FOLDER_HOME);
            if (!home) {
                throw std::runtime_error(SDL_GetError());
            }
            directory = std::filesystem::path(home) / directory;
#endif
            run_receiver(directory, default_port, stop,
                         [state](std::uint64_t done, std::uint64_t total) {
                             set_progress(*state, done, total);
                         },
                         [state](const std::string& message) {
                             set_status(*state, message);
                         });
        } catch (const std::exception& error) {
            set_status(*state, std::string("接收服务启动失败：") + error.what());
        }
    });
    std::jthread sender;
    bool running = true;
    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) {
                running = false;
            } else if (event.type == SDL_EVENT_KEY_DOWN) {
                if (event.key.key == SDLK_ESCAPE) {
                    running = false;
                } else if (event.key.key == SDLK_TAB) {
                    std::lock_guard lock(state->mutex);
                    state->active_field = state->active_field == Field::address
                                             ? Field::port
                                             : state->active_field == Field::port
                                                   ? Field::file
                                                   : Field::address;
                    state->select_all = false;
                } else if ((event.key.mod & SDL_KMOD_CTRL) &&
                           event.key.key == SDLK_A) {
                    std::lock_guard lock(state->mutex);
                    state->select_all = true;
                } else if ((event.key.mod & SDL_KMOD_CTRL) &&
                           event.key.key == SDLK_V) {
                    if (char* clipboard = SDL_GetClipboardText()) {
                        std::lock_guard lock(state->mutex);
                        auto& value = active_value(*state);
                        if (state->select_all) {
                            value.clear();
                            state->select_all = false;
                        }
                        const auto max_length = state->active_field == Field::file ? 4096U : 64U;
                        value.append(clipboard, std::min<std::size_t>(
                                                    std::char_traits<char>::length(clipboard),
                                                    max_length - std::min<std::size_t>(
                                                                     max_length, value.size())));
                        SDL_free(clipboard);
                    }
                } else if (event.key.key == SDLK_BACKSPACE) {
                    std::lock_guard lock(state->mutex);
                    auto& value = active_value(*state);
                    if (state->select_all) {
                        value.clear();
                        state->select_all = false;
                    } else {
                        remove_last_utf8_character(value);
                    }
                } else if (event.key.key == SDLK_RETURN &&
                           state->active_field == Field::file) {
                    begin_send(*state, sender);
                }
            } else if (event.type == SDL_EVENT_TEXT_INPUT) {
                std::lock_guard lock(state->mutex);
                auto& value = active_value(*state);
                if (state->select_all) {
                    value.clear();
                    state->select_all = false;
                }
                const auto max_length = state->active_field == Field::file ? 4096U : 64U;
                if (value.size() < max_length) {
                    value.append(event.text.text,
                                 std::min<std::size_t>(
                                     std::char_traits<char>::length(event.text.text),
                                     max_length - value.size()));
                }
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                       event.button.button == SDL_BUTTON_LEFT) {
                const float x = event.button.x;
                const float y = event.button.y;
                if (contains(address_box, x, y)) {
                    state->active_field = Field::address;
                } else if (contains(port_box, x, y)) {
                    state->active_field = Field::port;
                } else if (contains(file_box, x, y)) {
                    state->active_field = Field::file;
                } else if (contains(browse_button, x, y)) {
                    static const SDL_DialogFileFilter filters[] = {{"所有文件", "*"}};
                    SDL_ShowOpenFileDialog(
                        on_file_selected, new std::shared_ptr<AppState>(state), window,
                        filters, 1, nullptr, false);
                } else if (contains(send_button, x, y)) {
                    begin_send(*state, sender);
                }
                state->select_all = false;
            }
        }

        render(renderer, text, *state);
        SDL_RenderPresent(renderer);
        SDL_Delay(16);
    }

    receiver.request_stop();
    if (sender.joinable()) {
        sender.request_stop();
        sender.join();
    }
    if (receiver.joinable()) {
        receiver.join();
    }
    text.release_textures();
    TTF_CloseFont(font);
    TTF_Quit();
    SDL_StopTextInput(window);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}

} // namespace lantern
