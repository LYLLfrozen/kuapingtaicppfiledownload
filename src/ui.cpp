#include "lantern/transfer.hpp"
#include "lantern/ui.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#endif

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <set>
#include <chrono>
#include <condition_variable>
#include <cstdio>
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


using Clock = std::chrono::steady_clock;

struct Meter {
    std::string status;
    std::uint64_t done = 0, total = 0, sample = 0;
    Clock::time_point start{}, last{}, activity{};
    double rate = 0;
    bool complete = false;
    bool failed = false;

    void update(std::uint64_t bytes, std::uint64_t size) {
        activity = Clock::now();
        if (bytes == 0 || complete || failed || bytes < done || start == Clock::time_point{}) {
            start = last = activity;
            sample = bytes;
            rate = 0;
            complete = failed = false;
        }
        done = bytes;
        total = size;
        double seconds = std::chrono::duration<double>(activity - last).count();
        if (seconds >= 0.25) {
            rate = (done - sample) / seconds;
            last = activity;
            sample = done;
        }
    }

    void finish() {
        complete = true;
        rate = done / std::max(0.001, std::chrono::duration<double>(Clock::now() - start).count());
    }
};

enum class Job { list, upload, download };

struct Peer {
    std::string ip;
    Clock::time_point seen;
};

struct LocalFile {
    std::filesystem::path path;
    std::string name;
    std::uintmax_t size;
    std::filesystem::file_time_type modified;
};

struct AppState {
    std::set<int> selected;
    std::vector<std::string> rows;
    std::vector<LocalFile> local;
    int local_offset = 0;
    bool browsing = false, settings = false;
    std::string local_hint, settings_hint;
    std::filesystem::path preferences;
    int setting = 0;
    std::array<int,3> limits{3,0,0};
    std::array<std::string,3> draft;

    std::mutex mutex;
    std::filesystem::path directory = "received";
    std::string address, file;
    std::string port = std::to_string(default_port);
    Field active_field = Field::address;
    bool select_all = false, busy = false, listening = false;
    std::vector<Peer> peers;
    bool choosing = false, cancelling = false, saved = false;
    int peer_offset = 0;
    std::string discovery_error;
    bool downloading = false, pause_requested = false, paused = false;
    std::condition_variable_any resume;
    std::filesystem::path download_path;
    SharedFiles shares;
    bool share_received = true;
    std::vector<RemoteFile> files;
    int offset = 0;
    std::string hint = "输入目标 IP 后获取对方共享的文件";
    Meter task{"等待上传或下载"}, service{"正在启动接收服务…"};
    std::string checked_path, file_size;

    void clear_remote() {
        files.clear();
        selected.clear();
        rows.clear();
        offset = 0;
    }
};

constexpr SDL_FRect address_box{114, 83, 334, 38}, port_box{510, 83, 106, 38};
constexpr SDL_FRect devices_button{630,83,136,38}, list_button{776,83,136,38};
constexpr SDL_FRect file_box{114, 163, 460, 38}, browse_button{690, 163, 100, 38};
constexpr SDL_FRect send_button{802, 163, 110, 38};
constexpr SDL_FRect share_button{470, 14, 94, 34}, folder_button{572, 14, 110, 34};
constexpr SDL_FRect auto_button{690, 14, 142, 34}, clear_button{840, 14, 96, 34};
constexpr SDL_FRect pause_button{144,492,64,32}, cancel_button{214,492,62,32};
constexpr SDL_FRect reveal_button{282,492,100,32};
constexpr SDL_FRect local_button{24,632,118,34}, settings_button{152,632,118,34};
constexpr SDL_FRect all_button{420,232,70,30}, batch_button{498,232,140,30};
constexpr SDL_FRect refresh_button{646,232,90,30};
constexpr SDL_FRect apply_button{520,442,136,36}, close_button{414,442,94,36};
SDL_FRect setting_box(int i) { return {478,253.0f+52*i,178,36}; }
SDL_FRect locate_button(int i) { return {720,303.0f+40*i,90,32}; }
constexpr int visible_rows = 4;
constexpr SDL_Color muted{151,172,196,255}, bright{229,239,252,255}, blue{105,188,255,255},
                    green{74,217,179,255}, panel{23,35,51,255}, line{43,60,81,255},
                    danger{255,142,135,255};

std::string units(double value) {
    const char* suffix[] = {"B","KiB","MiB","GiB","TiB","PiB","EiB"};
    int i = 0;
    while (value >= 1024 && i < 6) {
        value /= 1024;
        ++i;
    }
    char result[48];
    std::snprintf(result, sizeof(result), i ? "%.2f %s" : "%.0f %s", value, suffix[i]);
    return result;
}

std::string file_type(const std::string& name) {
    const auto pos = name.rfind('.');
    if (!pos || pos == name.npos || pos + 1 == name.size()) return "文件";
    auto ext = name.substr(pos + 1);
    for (char& c : ext) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    return ext;
}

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

    void update_density(SDL_Window* window) {
        const float density = SDL_GetWindowPixelDensity(window);
        if (density <= 0 || density == density_) return;
        if (!TTF_SetFontSize(font_, 16.0f * density)) return;
        SDL_SetRenderScale(renderer_, density, density);
        density_ = density;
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

        // Align glyphs to backing pixels, including buttons with half-point centers.
        const SDL_FRect destination{SDL_roundf(x * density_) / density_,
                                    SDL_roundf(y * density_) / density_,
                                    item->second.width / density_, item->second.height / density_};
        SDL_RenderTexture(renderer_, item->second.texture, nullptr, &destination);
    }

    void fit(float x, float y, int width, const std::string& value, SDL_Color color = bright) {
        size_t n = 0;
        if (TTF_MeasureString(font_, value.c_str(), value.size(), int(width * density_), nullptr, &n)
            && n < value.size()) {
            TTF_MeasureString(font_, value.c_str(), value.size(), int((width - 20) * density_), nullptr, &n);
            draw(x, y, value.substr(0, n) + "…", color);
        } else {
            draw(x, y, value, color);
        }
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
    float density_ = 1.0f;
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
            if (TTF_Font* font = TTF_OpenFont(path.string().c_str(), 16.0F)) {
                return font;
            }
        }
    }
    return nullptr;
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

SDL_FRect download_button(int row) {
    return {822, 303.0F + row * 40, 90, 32};
}

constexpr SDL_FRect previous{752, 232, 76, 30}, next{836, 232, 76, 30};

void refresh_local(AppState& s) {
    namespace fs = std::filesystem;
    s.local.clear();
    std::error_code ec;
    for (fs::directory_iterator it(s.directory,ec); !ec && it != fs::directory_iterator{}; it.increment(ec)) {
        std::error_code error;
        const auto& path = it->path();
        if (!fs::is_regular_file(it->symlink_status(error)) || path.extension() == ".part") continue;
        const auto bytes = path.filename().u8string();
        std::string name(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        if (name.starts_with('.')) continue;
        const auto size = it->file_size(error);
        if (error) continue;
        const auto modified = it->last_write_time(error);
        if (!error) s.local.push_back({path, name, size, modified});
    }
    std::sort(s.local.begin(), s.local.end(), [](const auto& a, const auto& b) {
        return a.modified != b.modified ? a.modified > b.modified : a.name < b.name;
    });
    if (s.local_offset >= int(s.local.size())) s.local_offset = 0;
    s.local_hint = ec ? "无法读取接收目录" : "共 " + std::to_string(s.local.size()) + " 个文件，最近保存的在前";
}

bool remove_local(const LocalFile& item, const std::filesystem::path& directory) {
    namespace fs = std::filesystem;
    std::error_code ec;
    return item.path.parent_path() == directory &&
           !fs::is_symlink(fs::symlink_status(directory,ec)) && !ec &&
           fs::is_regular_file(fs::symlink_status(item.path,ec)) && !ec &&
           fs::file_size(item.path,ec) == item.size && !ec &&
           fs::last_write_time(item.path,ec) == item.modified && !ec &&
           fs::remove(item.path,ec);
}

bool confirm_delete(SDL_Window* window, const LocalFile& item) {
    const auto message = "确定永久删除以下文件？此操作无法撤销。\n\n" + item.name;
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 0, "取消"},
        {0, 1, "永久删除"}
    };
    SDL_MessageBoxData dialog{SDL_MESSAGEBOX_WARNING, window, "删除本地文件",
                              message.c_str(), 2, buttons, nullptr};
    int action = 0;
    return SDL_ShowMessageBox(&dialog, &action) && action == 1;
}

bool valid_limits(const std::array<int,3>& values) {
    return values[0] >= 1 && values[0] <= 8 && values[1] >= 0 && values[1] <= 999999 &&
           values[2] >= 0 && values[2] <= 999999;
}

void apply_settings(AppState& s) {
    std::array<int,3> values{};
    for (int i = 0; i < 3; ++i) values[i] = s.draft[i].empty() ? -1 : std::stoi(s.draft[i]);
    if (!valid_limits(values)) {
        s.settings_hint = "并发数为 1–8，速率为 0–999999 的整数";
        return;
    }
    s.limits = values;
    set_transfer_limits(values[1]*1024ULL, values[2]*1024ULL);
    std::ofstream out(s.preferences);
    out << values[0] << ' ' << values[1] << ' ' << values[2] << '\n';
    out.close();
    s.settings = false;
    s.select_all = false;
    s.hint = out ? "已保存传输设置" : "设置仅本次生效，无法写入配置文件";
}

void render(SDL_Renderer* r, TextRenderer& text, AppState& s) {
    float mx, my;
    SDL_GetMouseState(&mx, &my);
    auto button = [&](SDL_FRect b, std::string label, bool primary = false, bool enabled = true) {
        const bool hover = enabled && contains(b, mx, my);
        fill_rect(r, b, !enabled ? line : primary ?
            (hover ? SDL_Color{42,132,243,255} : SDL_Color{26,105,211,255}) :
            (hover ? SDL_Color{57,85,116,255} : SDL_Color{35,54,77,255}));
        const auto width = SDL_utf8strlen(label.c_str()) * 16;
        text.draw(b.x + (b.w - width) / 2, b.y + b.h / 2 - 11, label, enabled ? bright : muted);
    };
    auto field = [&](SDL_FRect box, Field id, const std::string& value, const char* hint) {
        const bool focus = id == s.active_field;
        fill_rect(r, box, focus && s.select_all ? SDL_Color{41,80,122,255} : SDL_Color{13,24,39,255});
        set_color(r, focus ? blue : line);
        SDL_RenderRect(r, &box);
        auto display = value;
        if (id == Field::file && !value.empty()) {
            // Keep the filename visible while editing long paths.
            auto start = value.size();
            for (int i = 0; start && i < 25; ++i) {
                --start;
                while (start && (value[start] & 0xc0) == 0x80) --start;
            }
            if (start) display = "…" + value.substr(start);
        }
        text.fit(box.x + 12, box.y + 8, int(box.w) - 24, value.empty() ? hint : display,
                 value.empty() ? muted : bright);
    };

    fill_rect(r, {0,0,960,680}, {12,21,34,255});
    // Paired arrows mark the two directions of a transfer.
    for (int d : {-1, 1}) {
        set_color(r, d == 1 ? blue : green);
        float x = 40 + d * 13, y = 31 - d * 6;
        for (int i = 0; i < 3; ++i) {
            SDL_RenderLine(r, x - d * 25, y+i, x, y+i);
            SDL_RenderLine(r, x, y+i, x-d*6, y+i-d*6);
        }
    }
    text.draw(68,20,"灯笼   /   局域网文件传输");
    text.draw(272,20,s.listening ? "●  监听 45987" : "●  未监听", s.listening ? green : danger);
    button(share_button, "共享文件");
    button(folder_button, "共享文件夹");
    button(auto_button, s.share_received ? "接收目录：开" : "接收目录：关", s.share_received);
    button(clear_button, "取消共享", false, s.share_received || !s.shares.empty());

    fill_rect(r,{24,64,912,76},panel);
    text.draw(44,91,"目标 IP",muted);
    field(address_box,Field::address,s.address,"输入对方的 IPv4 地址");
    text.draw(462,91,"端口",muted);
    field(port_box,Field::port,s.port,"端口");
    button(devices_button, s.choosing ? "返回文件" : "设备 (" + std::to_string(s.peers.size()) + ")", false, !s.busy);
    button(list_button,"获取远端文件",true,!s.busy);

    fill_rect(r,{24,148,912,68},panel);
    text.draw(44,171,"本地文件",muted);
    field(file_box,Field::file,s.file,"选择文件或输入路径");
    text.fit(584,171,104,s.file_size,muted);
    button(browse_button,"浏览");
    button(send_button,"上传",true,!s.busy);

    fill_rect(r,{24,226,912,248},panel);
    if (s.browsing) {
        text.draw(44,236,"本地下载",blue);
        text.fit(144,236,490,s.local_hint,muted);
        button(refresh_button,"刷新");
        button(previous,"上一页",false,s.local_offset > 0);
        button(next,"下一页",false,s.local_offset + visible_rows < int(s.local.size()));
        fill_rect(r,{25,268,910,32},{29,44,62,255});
        text.draw(48,273,"文件名",muted);
        text.draw(570,273,"大小",muted);
        text.draw(796,273,"操作",muted);
        if (s.local.empty()) text.draw(374,369,"接收目录中暂无文件",muted);
        for (int i=0; i<visible_rows && s.local_offset+i<int(s.local.size()); ++i) {
            const auto& item = s.local[s.local_offset+i];
            const float y = 308 + i*40;
            text.fit(48,y,505,item.name);
            text.draw(570,y,units(item.size),muted);
            button(locate_button(i),"定位");
            button(download_button(i),"删除");
            fill_rect(r,{44,y+31,868,1},line);
        }
    } else if (s.choosing) {
        text.draw(44,236,"局域网设备",blue);
        text.fit(152,236,585,s.discovery_error.empty() ?
                 "自动发现运行新版灯笼的设备，点击一行填入地址" : s.discovery_error, muted);
        button(previous,"上一页",false,s.peer_offset > 0);
        button(next,"下一页",false,s.peer_offset + visible_rows < int(s.peers.size()));
        fill_rect(r,{25,268,910,32},{29,44,62,255});
        text.draw(48,273,"IPv4 地址",muted);
        text.draw(506,273,"端口",muted);
        text.draw(851,273,"操作",muted);
        if (s.peers.empty()) text.draw(244,369,"尚未发现设备，请确认对方已打开灯笼，或手动输入 IP",muted);
        for (int i = 0; i < visible_rows && s.peer_offset+i < int(s.peers.size()); ++i) {
            const float y = 308 + i * 40;
            if (contains({25,y-8,910,40},mx,my)) fill_rect(r,{25,y-8,910,40},{29,48,69,255});
            text.draw(48,y,s.peers[s.peer_offset+i].ip);
            text.draw(506,y,std::to_string(default_port),muted);
            button(download_button(i),"选择");
            fill_rect(r,{44,y+31,868,1},line);
        }
    } else {
        text.draw(44,236,"远端文件",blue);
        text.fit(144,236,s.files.empty() ? 572 : 264,s.hint,muted);
        if (!s.files.empty()) {
            button(all_button,s.selected.size()==s.files.size() ? "清空" : "全选",false,!s.busy);
            button(batch_button,"下载所选 "+std::to_string(s.selected.size()),true,!s.busy && !s.selected.empty());
        }
        if (!s.files.empty()) {
            const int pages = (int(s.files.size()) + visible_rows - 1) / visible_rows;
            text.draw(646,236,std::to_string(s.offset / visible_rows + 1) + " / " +
                      std::to_string(pages),muted);
        }
        button(previous,"上一页",false,s.offset > 0);
        button(next,"下一页",false,s.offset + visible_rows < int(s.files.size()));
        fill_rect(r,{25,268,910,32},{29,44,62,255});
        text.draw(48,273,"文件名",muted);
        text.draw(506,273,"类型 / 进度",muted);
        text.draw(656,273,"大小",muted);
        text.draw(851,273,"操作",muted);
        if (s.files.empty()) {
            text.draw(341,369,"对方主动共享的文件会显示在这里",muted);
        }
        for (int i = 0; i < visible_rows && s.offset+i < int(s.files.size()); ++i) {
            const auto& f = s.files[s.offset+i];
            const float y = 308 + i * 40;
            if (contains({25,y-8,910,40},mx,my)) fill_rect(r,{25,y-8,910,40},{29,48,69,255});
            const int index = s.offset+i;
            const bool checked = s.selected.contains(index);
            const SDL_FRect check{46,y+2,18,18};
            fill_rect(r,check,checked ? blue : line);
            if (checked) {
                set_color(r,panel);
                SDL_RenderLine(r,49,y+10,54,y+15);
                SDL_RenderLine(r,54,y+15,61,y+6);
            }
            text.fit(78,y,414,f.name);
            const auto& status = s.rows[index];
            text.fit(506,y,134,status.empty() ? file_type(f.name) : status,
                     status=="失败" ? danger : status=="已保存" ? green : muted);
            text.draw(656,y,units(f.size));
            button(download_button(i),"下载",false,!s.busy);
            fill_rect(r,{44,y+31,868,1},line);
        }
    }
    auto meter = [&](float x, const char* label, const Meter& m, SDL_Color accent) {
        fill_rect(r,{x,486,450,134},panel);
        const double fraction = m.complete ? 1.0 : m.total ? double(m.done)/m.total : 0;
        text.draw(x+18,498,label,accent);
        text.draw(x+370,498,std::to_string(int(fraction*100))+"%",accent);
        text.fit(x+18,526,414,m.status,m.failed ? danger : bright);
        fill_rect(r,{x+18,558,414,6},line);
        if (fraction > 0) fill_rect(r,{x+18,558,float(414*fraction),6},accent);
        const double speed = !m.complete && (m.failed || Clock::now()-m.activity > std::chrono::seconds(1))
                             ? 0 : m.rate;
        text.draw(x+18,578,units(m.done)+" / "+units(m.total),muted);
        text.draw(x+264,578,(m.complete ? "平均 " : "")+units(speed)+"/s",accent);
    };
    meter(24,"上传 / 下载",s.task,blue);
    if (s.downloading && !s.saved && !s.task.complete) {
        button(pause_button, s.paused ? "继续" : s.pause_requested ? "暂停中" : "暂停",
               s.paused, !s.cancelling && (!s.pause_requested || s.paused));
        button(cancel_button,"取消",false,!s.cancelling);
    }
    button(reveal_button, "显示位置");
    meter(486,"接收 / 对外共享",s.service,green);
    button(local_button,s.browsing ? "返回远端" : "本地下载",s.browsing);
    button(settings_button,"传输设置");
    text.draw(288,638,"并发 " + std::to_string(s.limits[0]) + "   手动共享 " +
              std::to_string(s.shares.size()) + " 项",muted);
    text.draw(514,638,s.share_received ? "接收目录自动共享中，仅在可信网络使用。" : "接收目录自动共享已关闭。",muted);
    if (s.settings) {
        SDL_SetRenderDrawBlendMode(r,SDL_BLENDMODE_BLEND);
        fill_rect(r,{0,0,960,680},{0,0,0,165});
        SDL_SetRenderDrawBlendMode(r,SDL_BLENDMODE_NONE);
        fill_rect(r,{272,178,416,324},panel);
        text.draw(302,198,"传输设置",blue);
        text.draw(302,222,"限速为所有任务的合计值，0 表示不限速",muted);
        const char* names[] = {"并发下载数（1–8）","下载限速  KiB/s","上传限速  KiB/s"};
        for (int i=0; i<3; ++i) {
            const auto box = setting_box(i);
            text.draw(302,box.y+7,names[i]);
            fill_rect(r,box,i==s.setting && s.select_all ? line : SDL_Color{12,21,34,255});
            set_color(r,i==s.setting ? blue : line);
            SDL_RenderRect(r,&box);
            text.draw(box.x+12,box.y+7,s.draft[i]);
        }
        text.fit(302,405,360,s.settings_hint,s.settings_hint.starts_with("并发数") ? danger : muted);
        button(close_button,"取消");
        button(apply_button,"保存设置",true);
    }
}

bool reveal_download(const std::filesystem::path& file, const std::filesystem::path& directory) {
    std::error_code ec;
    const bool select = !file.empty() && std::filesystem::is_regular_file(file, ec);
    const auto path = std::filesystem::absolute(select ? file : directory, ec);
    if (ec) return false;
#ifdef _WIN32
    const auto folder = select ? path.parent_path() : path;
    if (!select) {
        std::filesystem::create_directories(folder, ec);
        if (ec) return false;
    }

    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool opened = false;
    if (select && (SUCCEEDED(init) || init == RPC_E_CHANGED_MODE)) {
        // With zero children the shell selects the absolute item in its parent.
        PIDLIST_ABSOLUTE item = nullptr;
        if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr))) {
            opened = SUCCEEDED(SHOpenFolderAndSelectItems(item, 0, nullptr, 0));
            CoTaskMemFree(item);
        }
    }
    if (!opened) {
        const auto result = ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr,
                                          nullptr, SW_SHOWNORMAL);
        opened = reinterpret_cast<INT_PTR>(result) > 32;
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return opened;
#else
#ifdef __APPLE__
    const char* args[] = {"/usr/bin/open", select ? "-R" : path.c_str(),
                          select ? path.c_str() : nullptr, nullptr};
#else
    const auto folder = select ? path.parent_path() : path;
    const char* args[] = {"xdg-open", folder.c_str(), nullptr};
#endif
    SDL_Process* process = SDL_CreateProcess(args, false);
    if (!process) return false;
    SDL_DestroyProcess(process);
    return true;
#endif
}

struct Dialog {
    std::shared_ptr<AppState> state;
    bool sharing;
    bool folder = false;
};

void SDLCALL on_file_selected(void* userdata, const char* const* paths, int) {
    std::unique_ptr<Dialog> dialog(static_cast<Dialog*>(userdata));
    auto& s = *dialog->state;
    std::lock_guard lock(s.mutex);
    if (!paths) {
        s.hint = "无法打开文件选择器";
        return;
    }
    if (!*paths) return;
    if (!dialog->sharing) {
        s.file = paths[0];
        return;
    }
    try {
        SharedFiles selected = s.shares;
        for (; *paths; ++paths) {
            auto path = path_from_utf8(*paths);
            if (std::find(selected.begin(), selected.end(), path) != selected.end()) continue;
            const auto status = std::filesystem::symlink_status(path);
            if (selected.size() >= max_shares ||
                !(dialog->folder ? std::filesystem::is_directory(status)
                                 : std::filesystem::is_regular_file(status))) {
                s.hint = "共享未更改，请选择普通文件或目录（最多 4096 项）";
                return;
            }
            selected.push_back(std::move(path));
        }
        s.shares = std::move(selected);
        s.hint = "本机共享列表已更新，对方可刷新查看";
    } catch (const std::exception&) {
        s.hint = "无法读取所选文件，共享未更改";
    }
}

void download_batch(AppState& s, const std::string& address, int port,
                    const std::vector<int>& jobs, int parallel, std::stop_token stop) {
    std::size_t next = 0, success = 0, failed = 0;
    std::uint64_t received = 0;
    std::filesystem::path last_saved;
    std::string last_error;
    auto run = [&] {
        while (!stop.stop_requested()) {
            std::unique_lock lock(s.mutex);
            s.resume.wait(lock, stop, [&] { return !s.pause_requested; });
            if (stop.stop_requested() || next == jobs.size()) return;
            const int index = jobs[next++];
            const auto& file = s.files[index];
            s.rows[index] = "连接中";
            lock.unlock();

            std::uint64_t previous = 0;
            bool saved = false;
            DownloadControl control;
            control.pause_requested = [&] {
                std::lock_guard guard(s.mutex);
                return s.pause_requested;
            };
            control.wait_for_resume = [&](std::stop_token token) {
                std::unique_lock guard(s.mutex);
                s.resume.wait(guard, token, [&] { return !s.pause_requested; });
            };
            int locations = 0;
            control.location = [&](const auto& path) {
                std::lock_guard guard(s.mutex);
                s.download_path = path;
                if (++locations == 2) {
                    saved = true;
                    last_saved = path;
                }
            };
            try {
                download_file(address, port, file, s.directory, stop,
                    [&](auto done, auto total) {
                        std::lock_guard guard(s.mutex);
                        received += done - previous;
                        previous = done;
                        if (s.paused) s.task.done = received;
                        else if (received) s.task.update(received, s.task.total);
                        s.rows[index] = std::to_string(total ? int(100.0 * done / total) : 0) + "%";
                    }, {}, control);
            } catch (const std::exception& e) {
                std::lock_guard guard(s.mutex);
                last_error = e.what();
            }
            lock.lock();
            if (saved) {
                ++success;
                s.rows[index] = "已保存";
                s.selected.erase(index);
            } else if (!stop.stop_requested()) {
                ++failed;
                s.rows[index] = "失败";
            }
            if (!s.pause_requested && !stop.stop_requested())
                s.task.status = "已保存 " + std::to_string(success) + " / " + std::to_string(jobs.size());
        }
    };
    std::vector<std::jthread> workers;
    for (int n = 0; n < std::min<int>(parallel, jobs.size()); ++n) workers.emplace_back(run);
    for (auto& worker : workers) worker.join();

    std::lock_guard lock(s.mutex);
    s.download_path = last_saved;
    s.saved = success == jobs.size();
    const auto summary = "已保存 " + std::to_string(success) + " / " + std::to_string(jobs.size());
    if (s.saved) {
        s.task.status = jobs.size() == 1 ? "下载完成  " + s.files[jobs.front()].name : summary;
        s.task.finish();
    } else {
        s.task.rate = 0;
        s.task.failed = failed > 0;
        s.task.status = (stop.stop_requested() ? "已取消，" : "失败 " + std::to_string(failed) + " 项，") + summary;
        if (failed) s.hint = last_error;
        for (int i : jobs)
            if (s.rows[i] != "已保存" && s.rows[i] != "失败") s.rows[i] = "已取消";
    }
}

void begin(AppState& s, std::jthread& worker, Job job, int row = -1) {
    if (s.busy) return;
    int port = 0;
    if (s.port.size() <= 5 && s.port.find_first_not_of("0123456789") == s.port.npos) {
        for (char c : s.port) port = port * 10 + c - '0';
    }
    if (s.address.empty() || port < 1 || port > 65535) {
        s.hint = "请输入目标 IPv4 地址和有效端口（1–65535）";
        return;
    }
    if (job == Job::upload && s.file.empty()) {
        s.hint = "请先选择要上传的文件";
        return;
    }
    std::vector<int> jobs;
    if (job == Job::download) {
        if (row >= 0) jobs.push_back(row);
        else jobs.assign(s.selected.begin(), s.selected.end());
        if (jobs.empty()) return;
        for (int i : jobs) s.rows[i] = "等待";
    }
    s.browsing = s.choosing = s.cancelling = s.saved = false;
    s.busy = true;
    s.downloading = job == Job::download;
    s.pause_requested = s.paused = false;
    if (s.downloading) s.download_path.clear();
    if (job == Job::list) {
        s.clear_remote();
        s.hint = "正在获取共享列表…";
    } else {
        s.task = Meter{"正在连接 " + s.address + "…"};
        for (int i : jobs) s.task.total += s.files[i].size;
        if (!jobs.empty()) {
            s.task.update(0, s.task.total);
            s.task.status = jobs.size() == 1 ? "下载中  " + s.files[jobs.front()].name :
                            "正在下载 " + std::to_string(jobs.size()) + " 个文件";
        }
        if (job == Job::upload) {
            try {
                s.task.total = std::filesystem::file_size(path_from_utf8(s.file));
            } catch (const std::exception&) {
                s.task.status = "无法读取本地文件，请检查路径";
                s.task.failed = true;
                s.busy = false;
                return;
            }
        }
    }
    worker = std::jthread([&s, job, port, jobs=std::move(jobs), parallel=s.limits[0], address=s.address, file=s.file](std::stop_token stop) {
        auto progress = [&](std::uint64_t done, std::uint64_t total) {
            std::lock_guard lock(s.mutex);
            s.task.update(done,total);
        };
        try {
            if (job == Job::list) {
                auto files = list_files(address,port,stop);
                std::lock_guard lock(s.mutex);
                s.files = std::move(files);
                s.rows.resize(s.files.size());
                s.hint = s.files.empty() ? "对方尚未共享文件" :
                         "共 " + std::to_string(s.files.size()) + " 项";
            } else if (job == Job::download) {
                download_batch(s, address, port, jobs, parallel, stop);
            } else {
                auto name = file.substr(file.find_last_of("/\\") + 1);
                {
                    std::lock_guard lock(s.mutex);
                    s.task.status = "上传中  " + name;
                }
                send_file(address,port,path_from_utf8(file),stop,progress,{});
                std::lock_guard lock(s.mutex);
                s.task.status = "上传完成  " + name;
                if (!stop.stop_requested()) s.task.finish();
            }
        } catch (const std::exception& error) {
            std::lock_guard lock(s.mutex);
            if (job == Job::list) s.hint = std::string("获取失败，请检查对方版本和地址。") + error.what();
            else {
                if (s.downloading) s.download_path.clear();
                s.task.status = error.what();
                s.task.failed = true;
            }
        }
        std::lock_guard lock(s.mutex);
        s.cancelling = s.downloading = s.paused = s.pause_requested = false;
        s.busy = false;
    });
}

std::jthread start_discovery(const std::shared_ptr<AppState>& state) {
    return std::jthread([state](std::stop_token stop) {
        try {
            discover_devices(stop, [&](const std::string& ip) {
                std::lock_guard lock(state->mutex);
                auto& peers = state->peers;
                for (auto& peer : peers) {
                    if (peer.ip == ip) {
                        peer.seen = Clock::now();
                        return;
                    }
                }
                if (peers.size() < 256) peers.push_back({ip, Clock::now()});
            });
        } catch (const std::exception& e) {
            std::lock_guard lock(state->mutex);
            state->discovery_error = e.what();
        }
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

    SDL_Window* window = SDL_CreateWindow("灯笼 - 局域网文件传输", 960, 680, SDL_WINDOW_HIGH_PIXEL_DENSITY);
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
#ifdef __APPLE__
    if (const auto* home = SDL_GetUserFolder(SDL_FOLDER_HOME)) {
        state->directory = path_from_utf8(home) / "received";
    }
#endif
    if (char* prefs = SDL_GetPrefPath("LanternTransfer","Lantern")) {
        state->preferences = path_from_utf8(prefs) / "limits.txt";
        SDL_free(prefs);
        std::ifstream in(state->preferences);
        std::array<int,3> values{};
        if (in >> values[0] >> values[1] >> values[2] && valid_limits(values)) {
            state->limits = values;
            set_transfer_limits(values[1]*1024ULL,values[2]*1024ULL);
        }
    }
    std::jthread discovery;
    std::jthread receiver([state, &discovery](std::stop_token stop) {
        try {
            std::filesystem::create_directories(state->directory);
            run_receiver(state->directory, default_port, stop,
                [&](std::uint64_t done, std::uint64_t total) {
                    std::lock_guard lock(state->mutex);
                    state->service.update(done,total);
                },
                [&](const std::string& message) {
                    std::lock_guard lock(state->mutex);
                    auto& m = state->service;
                    if (!state->listening) {
                        state->listening = true;
                        discovery = start_discovery(state);
                        m.status = "等待对方上传或下载";
                    } else {
                        m.status = message;
                        if (message.starts_with("已保存") || message == "传输完成。") m.finish();
                        if (message.starts_with("传输失败")) {
                            m.failed = true;
                            m.complete = false;
                        }
                    }
                },
                [&] {
                    std::lock_guard lock(state->mutex);
                    auto roots = state->shares;
                    if (state->share_received) roots.push_back(state->directory);
                    return roots;
                });
        } catch (const std::exception& error) {
            std::lock_guard lock(state->mutex);
            state->listening = false;
            state->service = Meter{error.what()};
            state->service.failed = true;
        }
    });
    std::jthread sender;
    auto& s = *state;
    auto page = [&](int direction) {
        auto& start = s.browsing ? s.local_offset : s.choosing ? s.peer_offset : s.offset;
        const int offset = start + direction * visible_rows;
        if (offset >= 0 && offset < int(s.browsing ? s.local.size() : s.choosing ? s.peers.size() : s.files.size())) start = offset;
    };
    auto edit = [&](const char* input) {
        if (s.busy) return;
        auto& value = active_value(s);
        if (s.select_all) value.clear();
        s.select_all = false;
        if (!input) remove_last_utf8_character(value);
        else if (value.size() + SDL_strlen(input) <= (s.active_field == Field::file ? 4096 : 64))
            value += input;
        if (s.active_field != Field::file) {
            s.clear_remote();
            s.hint = "按回车或点击获取远端文件";
        }
    };
    bool running = true;
    while (running) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            std::unique_lock lock(s.mutex);
            if (s.settings && event.type != SDL_EVENT_QUIT) {
                auto& value = s.draft[s.setting];
                if (event.type == SDL_EVENT_KEY_DOWN) {
                    const auto key = event.key.key;
                    if (key == SDLK_ESCAPE) s.settings = s.select_all = false;
                    else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) apply_settings(s);
                    else if (key == SDLK_TAB) {
                        s.setting = (s.setting+1)%3;
                        s.select_all = true;
                    } else if (key == SDLK_BACKSPACE) {
                        if (s.select_all) value.clear();
                        else if (!value.empty()) value.pop_back();
                        s.select_all = false;
                    } else if (key == SDLK_A && event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI))
                        s.select_all = true;
                } else if (event.type == SDL_EVENT_TEXT_INPUT) {
                    for (const char c : std::string_view(event.text.text)) {
                        if (c<'0' || c>'9') continue;
                        if (s.select_all) value.clear();
                        s.select_all = false;
                        if (value.size()<6) value += c;
                    }
                } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && event.button.button == SDL_BUTTON_LEFT) {
                    auto hit = [&](SDL_FRect box) { return contains(box,event.button.x,event.button.y); };
                    if (hit(apply_button)) apply_settings(s);
                    else if (hit(close_button)) s.settings = s.select_all = false;
                    else for (int i=0; i<3; ++i) if (hit(setting_box(i))) {
                        s.setting = i;
                        s.select_all = true;
                    }
                }
                continue;
            }
            if (event.type == SDL_EVENT_QUIT) {
                running = false;
            } else if (event.type == SDL_EVENT_KEY_DOWN) {
                const auto key = event.key.key;
                const bool ctrl = event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI);
                if (key == SDLK_ESCAPE && s.browsing) s.browsing = false;
                else if (key == SDLK_ESCAPE && s.choosing) s.choosing = false;
                else if (key == SDLK_ESCAPE) running = false;
                else if (key == SDLK_TAB) {
                    s.active_field = Field((int(s.active_field)+1)%3);
                    s.select_all = false;
                } else if (ctrl && key == SDLK_A) s.select_all = true;
                else if (ctrl && key == SDLK_V) {
                    if (char* clip = SDL_GetClipboardText()) {
                        edit(clip);
                        SDL_free(clip);
                    }
                } else if (key == SDLK_BACKSPACE) edit(nullptr);
                else if (key == SDLK_RETURN) begin(s,sender,s.active_field == Field::file ? Job::upload : Job::list);
                else if (key == SDLK_PAGEUP) page(-1);
                else if (key == SDLK_PAGEDOWN) page(1);
            } else if (event.type == SDL_EVENT_TEXT_INPUT) {
                edit(event.text.text);
            } else if (event.type == SDL_EVENT_MOUSE_WHEEL && event.wheel.y != 0) {
                page(event.wheel.y < 0 ? 1 : -1);
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                       event.button.button == SDL_BUTTON_LEFT) {
                auto hit = [&](SDL_FRect box) { return contains(box,event.button.x,event.button.y); };
                s.select_all = false;
                if (hit(settings_button)) {
                    s.settings = s.select_all = true;
                    s.setting = 0;
                    s.settings_hint = "限速立即生效，并发数从下一批开始生效";
                    for (int i=0; i<3; ++i) s.draft[i] = std::to_string(s.limits[i]);
                } else if (hit(local_button)) {
                    s.browsing = !s.browsing;
                    s.choosing = false;
                    s.local_offset = 0;
                    if (s.browsing) refresh_local(s);
                } else if (s.browsing && hit(refresh_button)) {
                    refresh_local(s);
                } else if (hit(devices_button) && !s.busy) {
                    s.browsing = false;
                    s.choosing = !s.choosing;
                    s.peer_offset = 0;
                } else if (hit(cancel_button) && s.downloading && !s.saved && !s.task.complete) {
                    s.cancelling = true;
                    s.task.status = "正在取消下载…";
                    sender.request_stop();
                } else if (hit(reveal_button)) {
                    const auto file = s.download_path;
                    const auto directory = s.directory;
                    lock.unlock();
                    const bool opened = reveal_download(file, directory);
                    lock.lock();
                    if (!opened) s.hint = "无法打开下载位置";
                    else if (s.hint == "无法打开下载位置") s.hint.clear();
                } else if (hit(pause_button) && s.downloading && !s.saved && !s.cancelling && !s.task.complete) {
                    s.pause_requested = s.paused = !s.paused;
                    s.task.status = s.paused ? "下载已暂停" : "继续下载中";
                    s.task.rate = 0;
                    if (s.paused) s.task.last = Clock::now();
                    else {
                        s.task.start += Clock::now() - s.task.last;
                        s.task.last = Clock::now();
                        s.task.sample = s.task.done;
                        s.resume.notify_all();
                    }
                } else if (hit(address_box)) s.active_field = Field::address;
                else if (hit(port_box)) s.active_field = Field::port;
                else if (hit(file_box)) s.active_field = Field::file;
                else if (hit(browse_button) || hit(share_button)) {
                    const bool sharing = hit(share_button);
                    lock.unlock();
                    SDL_ShowOpenFileDialog(on_file_selected, new Dialog{state,sharing},
                                           window,nullptr,0,nullptr,sharing);
                } else if (hit(folder_button)) {
                    lock.unlock();
                    SDL_ShowOpenFolderDialog(on_file_selected, new Dialog{state,true,true},
                                             window,nullptr,true);
                } else if (hit(auto_button)) {
                    s.share_received = !s.share_received;
                    s.hint = s.share_received ? "已自动共享接收目录" : "已关闭自动共享，手动共享仍有效";
                } else if (hit(clear_button)) {
                    s.share_received = false;
                    s.shares.clear();
                    s.hint = "已停止接受新的共享下载请求";
                } else if (hit(list_button)) begin(s,sender,Job::list);
                else if (hit(send_button)) begin(s,sender,Job::upload);
                else if (hit(previous)) page(-1);
                else if (hit(next)) page(1);
                else if (s.browsing) {
                    for (int i=0; i<visible_rows && s.local_offset+i<int(s.local.size()); ++i) {
                        const auto item = s.local[s.local_offset+i];
                        if (hit(locate_button(i))) {
                            if (!reveal_download(item.path,s.directory)) s.local_hint = "无法定位文件";
                            break;
                        }
                        if (!hit(download_button(i))) continue;
                        lock.unlock();
                        const bool confirmed = confirm_delete(window,item);
                        lock.lock();
                        if (confirmed) {
                            const bool removed = remove_local(item,s.directory);
                            if (removed && s.download_path == item.path) s.download_path.clear();
                            refresh_local(s);
                            s.local_hint = removed ? "已删除 " + item.name : "删除失败，请确认文件未变化且有写入权限";
                        }
                        break;
                    }
                } else if (s.choosing) {
                    for (int i = 0; i < visible_rows && s.peer_offset+i < int(s.peers.size()); ++i) {
                        if (!hit({25,300.0f+i*40,910,40})) continue;
                        s.address = s.peers[s.peer_offset+i].ip;
                        s.port = std::to_string(default_port);
                        s.active_field = Field::address;
                        s.clear_remote();
                        s.choosing = false;
                        s.hint = "已选择 " + s.address + "，点击获取远端文件";
                        break;
                    }
                } else if (!s.busy && hit(all_button)) {
                    if (s.selected.size()==s.files.size()) s.selected.clear();
                    else for (int i=0; i<int(s.files.size()); ++i) s.selected.insert(i);
                } else if (!s.busy && hit(batch_button)) {
                    begin(s,sender,Job::download);
                } else if (!s.busy) {
                    for (int i = 0; i < visible_rows && s.offset+i < int(s.files.size()); ++i) {
                        const int index = s.offset+i;
                        if (hit(download_button(i))) begin(s,sender,Job::download,index);
                        else if (hit({25,300.0f+i*40,790,40})) {
                            if (!s.selected.erase(index)) s.selected.insert(index);
                        }
                    }
                }
            }
        }
        {
            std::lock_guard lock(s.mutex);
            if (s.checked_path != s.file) {
                s.checked_path = s.file;
                s.file_size.clear();
                if (!s.file.empty()) {
                    try {
                        s.file_size = units(std::filesystem::file_size(path_from_utf8(s.file)));
                    } catch (const std::exception&) {
                        s.file_size = "未找到";
                    }
                }
            }
            const auto expiry = Clock::now() - std::chrono::seconds(12);
            std::erase_if(s.peers, [&](const Peer& peer) { return peer.seen < expiry; });
            if (s.peer_offset >= int(s.peers.size())) s.peer_offset = 0;
            text.update_density(window);
            render(renderer,text,s);
        }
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
    discovery.request_stop();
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
