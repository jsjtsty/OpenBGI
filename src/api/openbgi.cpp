#include "openbgi/openbgi.h"

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <ft2build.h>
#include FT_FREETYPE_H

extern "C" {
#include <libavutil/avutil.h>
}
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "bindings/system_subops.hpp"
#include "render/renderer.hpp"
#include "runtime/session.hpp"
#include "vm/vm.hpp"

namespace {

namespace fs = std::filesystem;

void copy_error(const std::string& msg, char* out, size_t size) {
    if (!out || size == 0) return;
    std::snprintf(out, size, "%s", msg.c_str());
}

fs::path path_from_utf8(std::string_view s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

bool parse_long(const char* text, long& value) {
    if (!text) return false;
    const char* end = text + std::strlen(text);
    auto result = std::from_chars(text, end, value);
    return result.ec == std::errc{} && result.ptr == end && value >= 0;
}

struct SdlQuitGuard {
    bool active = false;
    ~SdlQuitGuard() {
        if (active) SDL_Quit();
    }
};

void log_run_error(std::string_view log_file, const std::string& message) {
    if (log_file.empty()) return;
    std::ofstream log(path_from_utf8(log_file), std::ios::app);
    if (log) log << "ERROR: " << message << '\n';
}

void log_run_startup(std::string_view log_file, obgi::EngineSession& session, bool to_stderr) {
    const int sdl_ver = SDL_GetVersion();
    const char* gpu = session.renderer().driver_name();
    const std::string line =
        "OpenBGI " OPENBGI_VERSION
        " | SDL " + std::to_string(SDL_VERSIONNUM_MAJOR(sdl_ver)) + "." +
        std::to_string(SDL_VERSIONNUM_MINOR(sdl_ver)) + "." +
        std::to_string(SDL_VERSIONNUM_MICRO(sdl_ver)) +
        " (" + (gpu ? gpu : "unknown") + ")"
        " | FFmpeg " + av_version_info() +
        " | FreeType " + std::to_string(FREETYPE_MAJOR) + "." +
        std::to_string(FREETYPE_MINOR) + "." + std::to_string(FREETYPE_PATCH);
    if (!log_file.empty()) {
        std::ofstream log(path_from_utf8(log_file), std::ios::app);
        if (log) log << line << '\n';
    }
    if (to_stderr) std::fprintf(stderr, "%s\n", line.c_str());
}

#if defined(SDL_PLATFORM_IOS)
struct IosSession {
    std::unique_ptr<obgi::EngineSession> session;
    std::string log_file;
    obgi_run_completion completion;
    void* context;
    long frames_left;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    std::int64_t next_tick_ms = 0;

    void finish(const std::string& error = {}) {
        std::unique_ptr<IosSession> owner(this);
        SDL_SetiOSAnimationCallback(session->renderer().native_window(), 1, nullptr, nullptr);
        session.reset();
        SDL_Quit();
        SDL_SetiOSEventPump(true);
        if (!error.empty()) log_run_error(log_file, error);
        completion(context, error.empty() ? nullptr : error.c_str());
    }

    void frame() {
        using namespace std::chrono;
        if (frames_left == 0 || !session->pump_events()) return finish();

        const auto now = duration_cast<milliseconds>(steady_clock::now() - started).count();
        auto& system = session->system();
        const bool input_pending = std::any_of(system.input_pending.begin(), system.input_pending.end(),
                                               [](auto value) { return value != 0; }) || !system.wheel_events.empty();
        const bool tick_due = now >= next_tick_ms || input_pending;
        if (!tick_due && !session->wait_for_resources(steady_clock::now())) return;

        const auto status = tick_due ? session->tick(now) : session->resume_resources(now);
        if (!status) return finish(status.error().message);
        if (auto shown = session->present(); !shown) return finish(shown.error().message);
        if (system.quit_requested || *status == obgi::vm::FrameStatus::AllThreadsDead) return finish();

        if (tick_due) {
            --frames_left;
            next_tick_ms = session->machine().now_ms + std::max(system.frame_ms, 1u);
        }
    }
};
#endif

int run_game(int argc, char** argv, char* error, size_t error_size, void* window_scene,
             obgi_run_completion completion = nullptr, [[maybe_unused]] void* context = nullptr) {
    using namespace obgi;
    copy_error("", error, error_size);

    std::string game, driver_s, entry_arc = "autoload.arc", entry_name = "ipl._bp";
    std::string data_dir, resources_dir, shader_dir, log_file;
    std::vector<std::string> font_dirs;
    long frames = 20000;
    bool frames_set = false;
    bool window = false, launcher_mode = false;
    bool render_headless = false, async_resources = false, pace_headless = false;

    auto fail_run = [&](const std::string& msg) -> int {
        copy_error(msg, error, error_size);
        log_run_error(log_file, msg);
        if (!launcher_mode) std::fprintf(stderr, "obgi_run: %s\n", msg.c_str());
        return 1;
    };

    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        std::string a = argv[i];
        if (a == "--launcher") launcher_mode = true;
        else if (a == "--window") window = true;
        else if (a == "--render-headless") render_headless = true;
        else if (a == "--async-resources") async_resources = true;
        else if (a == "--pace-headless") pace_headless = true;
        else if (a == "--frames" && i + 1 < argc) {
            if (!parse_long(argv[++i], frames)) return fail_run("--frames requires a non-negative integer");
            frames_set = true;
        } else if (a == "--data-dir" && i + 1 < argc) data_dir = argv[++i];
        else if (a == "--resources-dir" && i + 1 < argc) resources_dir = argv[++i];
        else if (a == "--shader-dir" && i + 1 < argc) shader_dir = argv[++i];
        else if (a == "--font-dir" && i + 1 < argc) font_dirs.emplace_back(argv[++i]);
        else if (a == "--log-file" && i + 1 < argc) log_file = argv[++i];
        else if (a == "--driver" && i + 1 < argc) driver_s = argv[++i];
        else if (a == "--entry" && i + 2 < argc) {
            entry_arc = argv[++i];
            entry_name = argv[++i];
        } else if (a == "--game-dir" && i + 1 < argc) game = argv[++i];
        else if (!a.empty() && a[0] == '-') return fail_run("unknown or incomplete option: " + a);
        else if (game.empty()) game = a;
        else return fail_run("unexpected argument: " + a);
    }

    if (launcher_mode && !render_headless && !frames_set) window = true;
    if (window && !frames_set) frames = 0x7FFFFFFF;
    if (game.empty()) return fail_run("missing game directory");
#if defined(SDL_PLATFORM_IOS)
    if (completion && !window) return fail_run("the iOS launcher requires a windowed session");
#else
    if (completion) return fail_run("the callback-driven launcher is only available on iOS");
#endif

    SDL_SetMainReady();
    SdlQuitGuard sdl_guard{true};

    SessionOptions options;
    options.game_dir = path_from_utf8(game);
    if (!data_dir.empty()) options.data_dir = path_from_utf8(data_dir);
    if (!resources_dir.empty()) options.resources_dir = path_from_utf8(resources_dir);
    if (!shader_dir.empty()) options.shader_dir = path_from_utf8(shader_dir);
    for (const auto& fd : font_dirs) options.font_dirs.push_back(path_from_utf8(fd));
    options.window = window;
    options.window_scene = window_scene;
    options.render_offscreen = render_headless;
    options.async_resources = async_resources;
    options.deterministic = !window;
    options.driver = driver_s;

    auto created = EngineSession::create(std::move(options));
    if (!created) return fail_run(created.error().message);
    std::unique_ptr<EngineSession> session = std::move(*created);
    log_run_startup(log_file, *session, !launcher_mode && window);

    if (auto boot = session->boot(entry_arc, entry_name); !boot) {
        std::string msg = boot.error().message;
        session.reset();
        return fail_run(msg);
    }

#if defined(SDL_PLATFORM_IOS)
    if (completion) {
        auto run = std::unique_ptr<IosSession>(new IosSession{
            std::move(session), log_file, completion, context, frames});
        // UIKit dispatches native input between display-link callbacks.
        if (!SDL_SetiOSAnimationCallback(run->session->renderer().native_window(), 1,
                                         [](void* data) { static_cast<IosSession*>(data)->frame(); }, run.get())) {
            return fail_run(SDL_GetError());
        }
        SDL_SetiOSEventPump(false);
        sdl_guard.active = false;
        run.release();
        return 0;
    }
#endif

    auto& vm = session->machine();
    auto& system = session->system();
    const auto started = std::chrono::steady_clock::now();

    for (long f = 0; f < frames; ++f) {
        if (!session->pump_events()) break;

        const auto now_ms = window
            ? std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()
            : f * std::int64_t{16};
        auto st = session->tick(now_ms);
        if (st) {
            if (auto shown = session->present(); !shown) {
                std::string msg = shown.error().message;
                session.reset();
                return fail_run(msg);
            }
        }
        if (!st) {
            std::string msg = st.error().message;
            session.reset();
            return fail_run(msg);
        }
        if (system.quit_requested || *st == vm::FrameStatus::AllThreadsDead) break;

        if (window || pace_headless) {
            const auto deadline = window ? started + std::chrono::milliseconds(vm.now_ms + std::max(system.frame_ms, 1u))
                                         : started + std::chrono::milliseconds((f + 1) * 16);
            while (std::chrono::steady_clock::now() < deadline) {
                if (session->wait_for_resources(deadline)) {
                    const auto wake_ms = window ? std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()
                                                : now_ms;
                    auto resumed = session->resume_resources(wake_ms);
                    if (!resumed) {
                        std::string msg = resumed.error().message;
                        session.reset();
                        return fail_run(msg);
                    }
                    if (*resumed == vm::FrameStatus::AllThreadsDead || system.quit_requested) break;
                    if (auto shown = session->present(); !shown) {
                        std::string msg = shown.error().message;
                        session.reset();
                        return fail_run(msg);
                    }
                } else if (window && std::chrono::steady_clock::now() < deadline) {
                    if (!session->pump_events()) break;
                    if (std::any_of(system.input_pending.begin(), system.input_pending.end(), [](auto v) { return v != 0; }) ||
                        !system.wheel_events.empty())
                        break;
                }
            }
        } else if (async_resources && session->wait_for_resources(std::chrono::steady_clock::now())) {
            if (auto resumed = session->resume_resources(now_ms); !resumed) {
                std::string msg = resumed.error().message;
                session.reset();
                return fail_run(msg);
            }
        }
    }

    session.reset();
    return 0;
}

} // namespace

extern "C" {

int obgi_run(int argc, char** argv, char* error, size_t error_size) {
    return run_game(argc, argv, error, error_size, nullptr);
}

int obgi_run_in_window_scene(int argc, char** argv, char* error, size_t error_size, void* window_scene) {
    return run_game(argc, argv, error, error_size, window_scene);
}

int obgi_start_in_window_scene(int argc, char** argv, char* error, size_t error_size,
                              void* window_scene, obgi_run_completion completion, void* context) {
    if (!completion) {
        copy_error("missing session completion callback", error, error_size);
        return 1;
    }
    return run_game(argc, argv, error, error_size, window_scene, completion, context);
}

} // extern "C"
