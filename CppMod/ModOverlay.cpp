// Живые настройки coop.ini (LiveConfig) и надпись/этап входа Client (Overlay). Вынесено из dllmain.cpp без изменений логики.
#include <DynamicOutput/DynamicOutput.hpp>

#include "ModOverlay.h"
#include "ModGlobals.h"
#include "ZoneSaves.h"
#include "Game/Cached.h"
#include "Sync/CarSync.h"
#include "Sync/HudFeed.h"
#include "Sync/JoinStage.h"
#include "Sync/PartsSync.h"
#include "Sync/PassengerSaveSync.h"
#include "Sync/PassengerSync.h"
#include "Sync/Presence.h"
#include "Sync/GestureWheel.h"

#include <chrono>
#include <format>

using namespace RC;
using namespace RC::Unreal;

// Живые настройки: лаунчер правит coop.ini, пока игра идёт. Раз в секунду смотрим время изменения файла и применяем то, что можно без
// перезапуска (правила пассажира, оверлей). Роль, адрес и порт читаются только при старте.
namespace LiveConfig
{
    void tick()
    {
        static auto last = std::chrono::steady_clock::now();
        static std::filesystem::file_time_type seen{};
        auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::seconds(1)) return;
        last = now;
        std::error_code ec;
        auto path = ZoneSave::CoopDir.parent_path() / "coop.ini";
        auto t = std::filesystem::last_write_time(path, ec);
        if (ec || t == seen) return;
        seen = t;
        HudFeed::config_changed();
        auto c = Net::load_config(path);
        g_net_config.status_overlay = c.status_overlay;
        g_net_config.restrict_interactions = c.restrict_interactions;
        g_net_config.camera_follow = c.camera_follow;
        g_net_config.exit_side_cm = c.exit_side_cm;
        g_net_config.client_parts = c.client_parts;
        g_net_config.hand_scale = c.hand_scale;
        g_net_config.hand_fx = c.hand_fx; // Presence::tick сам пересоберёт предмет у куклы
        Presence::set_driver_seat(c.driver_x, c.driver_y, c.driver_z, c.driver_yaw, c.driver_roll); // кукла водителя пересядет сама
        g_net_config.gesture_key = c.gesture_key;
        GestureWheel::set_key(c.gesture_key); // колесо жестов: новая клавиша действует сразу
        PassengerSync::set_restrict_interactions(c.restrict_interactions);
        PassengerSync::set_camera_follow(c.camera_follow);
        PassengerSync::set_exit_side_cm(c.exit_side_cm);
        PartsSync::set_client_parts(c.client_parts);
        g_net_config.autosave = c.autosave, g_net_config.autosave_quiet_s = c.autosave_quiet_s;
        PassengerSync::apply_config(c);
        CarSync::apply_config(c);
        Output::send<LogLevel::Verbose>(STR("[Config] live settings applied: doors-only={} camera-follows={} exit={} cm passenger-parts={} overlay={}\n"), c.restrict_interactions, c.camera_follow, c.exit_side_cm,
                                        c.client_parts, c.status_overlay);
    }
} // namespace LiveConfig

// Надпись поверх игры (Game/StatusOverlay), текст для игрока — по-английски. Только Client: Host ничего не ждёт.
namespace Overlay
{
    constexpr uint64_t LoadingTimeoutMs = 90'000; // карта так и не загрузилась — не висим вечно
    constexpr uint64_t StartDelayMs = 3'000;      // окно-надпись не раньше, чем через 3 с после первой загруженной карты
    bool g_world_synced = false;                  // присланная зона загружена в этом подключении
    uint64_t g_ready_at_ms = 0;                   // 0 — карта ещё ни разу не загружалась

    void on_map_loaded()
    {
        if (!g_ready_at_ms) g_ready_at_ms = ZoneLoad::now_ms() + StartDelayMs;
        if (ZoneLoad::g_loading_since_ms.exchange(0))
        {
            g_world_synced = true;
            Output::send<LogLevel::Verbose>(STR("[Timeline] +{} мс: карта хоста загружена\n"), ZoneSave::since_connect());
        }
    }

    // Что сейчас происходит — для надписи в игре и для лаунчера (status.txt phase=), ASCII. Пусто у Client — всё готово
    std::wstring phase()
    {
        if (g_net_config.role == Net::Role::Host)
            return Net::connected() ? L"hosting - the passenger is connected" : L"hosting - waiting for the passenger's game";
        if (g_net_config.role != Net::Role::Client) return L"co-op is off (no role in coop.ini)";
        if (!g_ready_at_ms) return L"game is starting...";
        if (!Net::connected()) g_world_synced = false;
        uint64_t since = ZoneLoad::g_loading_since_ms;
        // тексты — как карточка загрузки HUD (docs/design/HUD_PLAN.md): у игрока «водитель», не «host»
        if (since && ZoneLoad::now_ms() - since < LoadingTimeoutMs) return L"loading the driver's world - please wait...";
        if (int percent = Net::zone_progress(); percent >= 0) return std::format(L"receiving the world from the driver - {}%", percent);
        if (!Net::connected()) return L"waiting for the driver's game...";
        if (PassengerSaveSync::restore_pending()) return L"restoring your inventory from the driver";
        if (!g_world_synced) return L"connected - waiting for the driver's world...";
        return {};
    }

    // phase() строит строки (format, wstring) — вызывается из тика каждый кадр, а меняется редко: пересчёт раз в 250 мс
    std::wstring g_phase;
    std::string g_phase_ascii;
    uint64_t g_phase_at_ms = 0;

    const std::wstring& phase_cached()
    {
        uint64_t now = ZoneLoad::now_ms();
        if (!g_phase_at_ms || now - g_phase_at_ms >= 250)
        {
            g_phase_at_ms = now;
            g_phase = phase();
            g_phase_ascii.clear();
            for (wchar_t c : g_phase) g_phase_ascii += static_cast<char>(c); // phase — ASCII
        }
        return g_phase;
    }

    const std::string& phase_ascii()
    {
        phase_cached();
        return g_phase_ascii;
    }

    // Этап входа Client — для карточки в HUD (hud.lua, status.txt: stage/attempt/in_world). Порядок как в phase(): сначала то, что видно игроку
    std::string stage_lines()
    {
        static bool was_connected = false;
        phase_cached(); // g_world_synced обновляется в phase()
        bool connected = Net::connected();
        if (connected) was_connected = true;
        std::string out = std::format("in_world={}\n", Cached::character() ? 1 : 0);
        if (g_net_config.role != Net::Role::Client) return out;
        uint64_t since = ZoneLoad::g_loading_since_ms;
        JoinStage::In in;
        in.version_mismatch = Net::version_mismatch();
        in.ready = g_ready_at_ms != 0;
        in.loading = since && ZoneLoad::now_ms() - since < LoadingTimeoutMs;
        in.connected = connected;
        in.was_connected = was_connected;
        in.receiving = Net::zone_progress() >= 0;
        in.restoring = PassengerSaveSync::restore_pending();
        in.world_synced = g_world_synced;
        out += std::format("stage={}\nattempt={}\n", JoinStage::of(in), Net::connect_attempts());
        return out;
    }

    std::wstring text()
    {
        if (g_net_config.role != Net::Role::Client || !g_net_config.status_overlay) return {};
        // Второй ПК упал при запуске игры, через ~2 с после загрузки мода (dxgi, RTSS в процессе; дамп 23:51): в первые секунды
        // игра ещё создаёт окно и устройство отрисовки — наше окно topmost и сообщения её окну в это время ни к чему
        if (!g_ready_at_ms || ZoneLoad::now_ms() < g_ready_at_ms) return {};
        return phase_cached(); // заголовок «Joining the driver's world» рисует само окно
    }
} // namespace Overlay
