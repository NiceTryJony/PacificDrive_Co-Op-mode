// Pacific Drive Coop — C++ часть (спека, раздел 5).
// Этап 0: ZoneSave (F10, Host сохраняет зону) + ZoneLoad (F11, Client загружает её) — риск 6.2, docs/archive/SEED_SYNC.md.
#include <Mod/CppUserModBase.hpp>
#include <DynamicOutput/DynamicOutput.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UObject.hpp>
#include <Unreal/UFunction.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/Hooks/Hooks.hpp>

#include "LaunchGate.h"
#include "Game/Cached.h"
#include "Game/ItemProps.h"
#include "Game/ObjectDump.h"
#include "Game/StatusOverlay.h"
#include "Game/UFunctionCall.h"
#include "Networking/Net.h"
#include "Sync/CarSync.h"
#include "Sync/DoorSync.h"
#include "Sync/PassengerSaveSync.h"
#include "Sync/Notify.h"
#include "Sync/StatusFile.h"
#include "Sync/SystemsSync.h"
#include "Sync/GarageSync.h"
#include "Sync/PartsSync.h"
#include "Sync/TrunkSync.h"
#include "Sync/Diag.h"
#include "Sync/GestureWheel.h"
#include "Sync/ZoneTrace.h"
#include "Sync/QuirkSync.h"
#include "Sync/AnchorSync.h"
#include "Sync/RadioSync.h"
#include "Sync/Guard.h"
#include "Sync/HeapGuard.h"
#include "Sync/HudFeed.h"
#include "Sync/DriveProbe.h"
#include "Sync/GateSync.h"
#include "Sync/WeatherSync.h"
#include "Sync/WorldItemSync.h"
#include "Sync/LeechSync.h"
#include "Sync/LootSync.h"
#include "Sync/PassengerSync.h"
#include "Sync/Presence.h"
#include "Sync/GarageUpgradeSync.h"
#include "Sync/UpgradeSync.h"
#include "Sync/WorldSync.h"
#include "ModGlobals.h"
#include "ModOverlay.h"
#include "ZoneSaves.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <string>
#include <vector>

using namespace RC;
using namespace RC::Unreal;

Net::Config g_net_config;
Net::Events g_net_events; // колбэки заполняются в on_unreal_init
std::atomic<bool> g_selftest_item_props{false}; // Ctrl+F9: записать−прочитать−вернуть значения свойств предметов рюкзака
std::atomic<bool> g_dump_object{false}; // Ctrl+F5: снимок объекта под прицелом (JSON-файл)
std::atomic<bool> g_dump_tintable{false}; // Ctrl+F4: поля IP_Tintable (краска, оклейка) у дверей в лог
std::atomic<bool> g_dump_item_props{false}; // Ctrl+F8: значения свойств предметов рюкзака в лог (читаются в игровом тике)

std::string g_version; // ModVersion для окна статуса


class PacificDriveCoop : public CppUserModBase
{
public:
    PacificDriveCoop() : CppUserModBase()
    {
        ModName = STR("PacificDriveCoop");
        ModVersion = STR("0.19.4");
        for (auto c : ModVersion) g_version += static_cast<char>(c); // версия — ASCII
        ModDescription = STR("2-player LAN coop: driver + passenger");
        ModAuthors = STR("sanokoo");

        // Ctrl: голые F10/F11 жмут случайно (F11 — полный экран во многих программах), а F11 грузит кооп-слот
        register_keydown_event(Input::Key::F10, {Input::ModifierKey::CONTROL}, [] { ZoneSave::g_requested = true; });
        register_keydown_event(Input::Key::F11, {Input::ModifierKey::CONTROL}, [] { ZoneLoad::g_requested = true; });
        register_keydown_event(Input::Key::E, {Input::ModifierKey::CONTROL}, [] { PassengerSync::g_key_pressed = true; });
        register_keydown_event(Input::Key::Q, {Input::ModifierKey::CONTROL}, [] { if (g_net_config.client_drive) PassengerSync::g_key_driver = true; }); // сесть за руль (Client, client_drive=1)
        register_keydown_event(Input::Key::F12, {Input::ModifierKey::CONTROL}, [] { LootSync::g_simulate_peer_pick = true; });
        register_keydown_event(Input::Key::F8, {Input::ModifierKey::CONTROL}, [] { g_dump_item_props = true; }); // диагностика свойств предметов рюкзака
        register_keydown_event(Input::Key::F4, {Input::ModifierKey::CONTROL}, [] { g_dump_tintable = true; });
        register_keydown_event(Input::Key::F5, {Input::ModifierKey::CONTROL}, [] { g_dump_object = true; });
        register_keydown_event(Input::Key::F6, {Input::ModifierKey::CONTROL}, [] { Diag::g_snapshot_requested = true; }); // полный срез в лог
        register_keydown_event(Input::Key::F9, {Input::ModifierKey::CONTROL}, [] { g_selftest_item_props = true; }); // самопроверка записи свойств
        register_keydown_event(Input::Key::F7, {Input::ModifierKey::CONTROL}, [] { ZoneTrace::g_mark_requested = true; }); // метка «здесь что-то не так»
        Output::send<LogLevel::Verbose>(STR("[PacificDriveCoop] {} loaded, Ctrl+F10 = сохранить зону, Ctrl+F11 = загрузить зону (клиент), Ctrl+E = сесть/выйти (пассажир)\n"), ModVersion);
    }

    ~PacificDriveCoop() override
    {
        GestureWheel::on_map_loaded(); // выгрузка мода: камера не должна остаться замороженной
        if (m_tick_id) Hook::UnregisterCallback(m_tick_id);
        if (m_load_map_id) Hook::UnregisterCallback(m_load_map_id);
        if (m_load_map_pre_id) Hook::UnregisterCallback(m_load_map_pre_id);
        ZoneTrace::uninstall();
        WorldSync::uninstall();
        Net::stop();
        StatusOverlay::stop();
    }

    auto on_unreal_init() -> void override
    {
        g_net_events.log = [](const std::wstring& msg) { Output::send<LogLevel::Verbose>(STR("{}\n"), msg); };
        g_net_events.on_connected = [] {
            ZoneSave::g_connect_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
            Output::send<LogLevel::Verbose>(STR("[Timeline] +0 мс: подключено\n"));
            AutoSave::on_client_connected();
            DoorSync::on_connected(g_net_config.role == Net::Role::Host);
            SystemsSync::on_connected(g_net_config.role == Net::Role::Host);
            GarageSync::on_connected(g_net_config.role == Net::Role::Host);
            PartsSync::on_connected(g_net_config.role == Net::Role::Host);
            TrunkSync::on_connected(g_net_config.role == Net::Role::Host);
            PassengerSaveSync::on_connected(g_net_config.role == Net::Role::Host);
        };
        g_net_events.on_passenger_save = [](std::vector<uint8_t>&& file) { PassengerSaveSync::on_save(std::move(file), g_net_config.role == Net::Role::Host); };
        g_net_events.on_passenger_request = [](const Coop::SaveRequestBody& body) { PassengerSaveSync::on_request(body, g_net_config.role == Net::Role::Host); };
        PassengerSaveSync::init(&g_net_events, ZoneSave::CoopDir / "passenger.sav");
        g_net_events.on_systems = SystemsSync::on_systems;
        g_net_events.on_garage_door = [](Coop::PacketId id, const Coop::GarageDoorBody& body) { GarageSync::on_garage_door(id, body, g_net_config.role == Net::Role::Host); };
        g_net_events.on_part = PartsSync::on_part;
        g_net_events.on_part_request = PartsSync::on_part_request;
        g_net_events.on_trunk = [](Coop::PacketId id, uint16_t count, const std::string& path, const std::vector<Coop::TrunkValue>& values) {
            TrunkSync::on_packet(id, count, path, values, g_net_config.role == Net::Role::Host);
        };
        g_net_events.on_door = [](Coop::PacketId id, const Coop::DoorBody& body) { DoorSync::on_door(id, body, g_net_config.role == Net::Role::Host); };
        g_net_events.on_pose = Presence::on_pose;
        Net::on(Coop::DriveInput, DriveProbe::on_input); // только Host получает эти пакеты
        Net::on(Coop::DriveAction, DriveProbe::on_action);
        Net::on(Coop::LeechSpawn, LeechSync::on_spawn); // Client
        Net::on(Coop::LeechState, LeechSync::on_state); // Client
        Net::on(Coop::LeechGone, LeechSync::on_gone);   // Client
        Net::on(Coop::LeechHello, LeechSync::on_hello); // Host
        Net::on(Coop::LeechAction, LeechSync::on_action); // Host
        g_net_events.on_car_state = CarSync::on_car_state;
        g_net_events.on_loot = [](Coop::PacketId id, const Coop::LootBody& body) { LootSync::on_loot(id, body, g_net_config.role == Net::Role::Host); };
        g_net_events.on_seat = [](Coop::PacketId id, const Coop::SeatBody& body) { PassengerSync::on_seat(id, body, g_net_config.role == Net::Role::Host); };
        g_net_events.on_quirk_set = QuirkSync::on_quirk_set;
        g_net_events.on_quirk_cure = QuirkSync::on_quirk_cure;
        g_net_events.on_quirk_know = QuirkSync::on_quirk_know;
        g_net_events.on_anchor = [](Coop::PacketId id, const Coop::AnchorBody& body) { // якорь, портал выхода, метка Ctrl+F7
            if (id == Coop::Mark) ZoneTrace::on_peer_mark(body);
            else AnchorSync::on_anchor(id, body);
        };
        g_net_events.on_hazard = AnchorSync::on_hazard; // аномалии от взятия якоря
        g_net_events.on_census = ZoneTrace::on_peer_census; // сверка зоны
        g_net_events.on_weather = WeatherSync::on_weather;
        g_net_events.on_gate = GateSync::on_gate;
        g_net_events.on_hand = Presence::on_hand;
        g_net_events.on_gesture = Presence::on_gesture;
        g_net_events.on_radio = RadioSync::on_radio;
        g_net_events.on_world_item = WorldItemSync::on_world_item;
        g_net_events.on_zone_save = [](std::vector<uint8_t>&& file) {
            std::error_code ec;
            std::filesystem::create_directories(ZoneSave::CoopDir, ec);
            if (!ZoneSave::write_atomic(ZoneSave::ZoneFile, file.data(), file.size()))
            {
                Output::send<LogLevel::Error>(STR("[ZoneSave] не удалось записать {} — зона НЕ загружается\n"), ZoneSave::ZoneFile.wstring());
                return;
            }
            Output::send<LogLevel::Verbose>(STR("[Timeline] +{} мс: сейв зоны получен и записан\n"), ZoneSave::since_connect());
            StatusFile::mark_world_saved();
            Notify::push(Notify::Kind::Info, "Got the driver's world, loading it");
            ZoneLoad::g_requested = true; // клиент сразу грузит присланную зону
        };
        Notify::init(ZoneSave::CoopDir / "notify.txt");
        RadioSync::init(ZoneSave::CoopDir);
        Diag::init(ZoneSave::CoopDir);
        g_net_config = Net::load_config(ZoneSave::CoopDir.parent_path() / "coop.ini");
        PassengerSync::set_seat_offsets(g_net_config.seat_x, g_net_config.seat_y, g_net_config.seat_z, g_net_config.seat_right_x, g_net_config.seat_right_y,
                                        g_net_config.seat_right_z);
        Presence::set_driver_seat(g_net_config.driver_x, g_net_config.driver_y, g_net_config.driver_z, g_net_config.driver_yaw, g_net_config.driver_roll);
        GestureWheel::set_key(g_net_config.gesture_key);
        PassengerSync::set_restrict_interactions(g_net_config.restrict_interactions);
        PassengerSync::set_camera_follow(g_net_config.camera_follow);
        PassengerSync::set_exit_side_cm(g_net_config.exit_side_cm);
        PartsSync::set_client_parts(g_net_config.client_parts);
        PassengerSync::apply_config(g_net_config);
        CarSync::apply_config(g_net_config);
        WorldSync::install(g_net_config.world_sync);
        UpgradeSync::install();
        GarageUpgradeSync::install();
        if (g_net_config.role == Net::Role::Off)
            Output::send<LogLevel::Verbose>(STR("[Net] выключено (нет role=host|client в Mods\\PacificDriveCoop\\coop.ini)\n"));
        else
            Net::start(g_net_config, g_net_events);

        m_tick_id = Hook::RegisterEngineTickPreCallback(
                [](Hook::TCallbackIterationData<void>&, UEngine*, float delta_seconds, bool) {
                    const bool host = g_net_config.role == Net::Role::Host;
                    // Каждый модуль — через Guard: сбой одного не роняет игру (Sync/Guard.h); id < Diag::PerfCount попадает ещё и в замер [Perf]
                    auto step = [](int id, const wchar_t* name, auto&& fn) {
                        auto run = [&] {
                            auto r = Guard::run(id, fn);
                            if (r.state == Guard::State::Fault || r.state == Guard::State::Disabled)
                                Output::send<LogLevel::Error>(STR("[Guard] модуль {} упал ({}){}\n"), name, r.code ? std::format(L"SEH {:#X}", r.code) : std::wstring(L"C++ исключение"),
                                                              r.state == Guard::State::Disabled ? STR(" — выключен до смены карты") : STR(""));
                        };
                        if (id < Diag::PerfCount) Diag::perf(id, run);
                        else run();
                    };
                    step(0, L"Net", [&] { Net::tick(g_net_events); });
                    step(1, L"Presence", [&] { Presence::tick(delta_seconds, g_net_config.hand_fx, g_net_config.hand_scale, g_net_config.role == Net::Role::Host); });
                    step(2, L"CarSync", [&] { CarSync::tick(delta_seconds, host); });
                    step(3, L"PassengerSync", [&] { PassengerSync::tick(host); });
                    step(4, L"LootSync", [&] { LootSync::tick(host); });
                    step(5, L"DoorSync", [&] { DoorSync::tick(host); });
                    step(6, L"SystemsSync", [&] { SystemsSync::tick(host); });
                    step(7, L"GarageSync", [&] { GarageSync::tick(host); });
                    step(8, L"PartsSync", [&] { PartsSync::tick(host); });
                    step(9, L"TrunkSync", [&] { TrunkSync::tick(host); });
                    step(10, L"Diag", [&] { Diag::tick(host); });
                    step(11, L"PassengerSaveSync", [&] { PassengerSaveSync::tick(host, ZoneLoad::current_slot_file); });
                    step(12, L"StatusFile", [&] { StatusFile::tick(ZoneSave::CoopDir / "status.txt", g_version, g_net_config.role, Overlay::phase_ascii(), Overlay::stage_lines()); });
                    step(13, L"QuirkSync", [&] { QuirkSync::tick(host); });
                    step(14, L"AnchorSync", [&] { AnchorSync::tick(host); });
                    step(15, L"ZoneTrace", [&] { ZoneTrace::tick(); });
                    step(31, L"LiveConfig", [&] { LiveConfig::tick(); });
                    step(34, L"GestureWheel", [&] { GestureWheel::tick(delta_seconds); }); // id 34 — вне замера [Perf] (PerfCount 18)
                    step(16, L"HudFeed", [&] { HudFeed::tick(ZoneSave::CoopDir / "hud.txt", host); }); // id < PerfCount — в замере [Perf]
                    step(33, L"RadioSync", [&] { RadioSync::tick(host); });
                    step(18, L"WeatherSync", [&] { WeatherSync::tick(host); });
                    step(19, L"GateSync", [&] { GateSync::tick(host); });
                    step(20, L"HeapGuard", [&] { HeapGuard::tick(host, g_net_config.heap_test); });
                    step(21, L"DriveProbe", [&] { DriveProbe::tick(g_net_config.drive_probe_throttle, g_net_config.drive_probe_steer); });
                    step(22, L"DriveProbeClient", [&] { DriveProbe::client_tick(!host && g_net_config.client_drive && PassengerSync::driving() && Net::connected()); });
                    step(23, L"WorldItemSync", [&] { WorldItemSync::tick(host); });
                    step(32, L"LeechSync", [&] { LeechSync::tick(host); });
                    step(17, L"WorldSync", [&] { WorldSync::tick(host); }); // id < PerfCount — в замере [Perf] (Р1а)
                    step(24, L"Notify", [&] { Notify::tick(Net::connected(), host, DoorSync::known_mask()); });
                    step(25, L"PerfReport", [&] { Diag::perf_report(); });
                    step(26, L"Dumps", [&] {
                        if (g_dump_item_props.exchange(false)) ItemProps::dump_backpack();
                        if (g_selftest_item_props.exchange(false)) ItemProps::selftest_write();
                        if (g_dump_tintable.exchange(false)) ItemProps::dump_tintable();
                        if (g_dump_object.exchange(false)) ObjectDump::dump_target();
                    });
                    step(27, L"StatusOverlay", [&] { StatusOverlay::set(Overlay::text()); });
                    step(28, L"AutoSave", [&] { AutoSave::tick(); });
                    step(29, L"ZoneSave", [&] { ZoneSave::tick(); });
                    step(30, L"ZoneLoad", [&] { ZoneLoad::tick(); });
                    step(31, L"UpgradeSync", [&] { UpgradeSync::tick(host); });
                    step(32, L"GarageUpgradeSync", [&] { GarageUpgradeSync::tick(host); });
                },
                {false, false, STR("PacificDriveCoop"), STR("ZoneSave")});
        m_load_map_pre_id = Hook::RegisterLoadMapPreCallback(
                [](Hook::TCallbackIterationData<bool>&, UEngine*, FWorldContext&, FURL, UPendingNetGame*, FString&) {
                    UFunctionCall::clear_cache(); // старый мир выгружается: классы уйдут, их адреса займут новые (повтор — в LoadMapPost)
                    AnchorSync::on_map_loading();
                    LeechSync::on_map_loading();
                    WorldSync::on_map_loading();
                },
                {false, true, STR("PacificDriveCoop"), STR("MapLoading")});
        m_load_map_id = Hook::RegisterLoadMapPostCallback(
                [](Hook::TCallbackIterationData<bool>&, UEngine*, FWorldContext&, FURL, UPendingNetGame*, FString&) {
                    AutoSave::g_map_loaded = true;
                    Guard::reset(); // выключенные сбоем модули получают второй шанс на новой карте
                    Cached::on_map_loaded(); // списки объектов (Cached::All) — перечитать на новой карте
                    UFunctionCall::clear_cache();
                    Overlay::on_map_loaded();
                    Presence::on_map_loaded();
                    GestureWheel::on_map_loaded();
                    CarSync::on_map_loaded();
                    PassengerSync::on_map_loaded();
                    LootSync::on_map_loaded();
                    DoorSync::on_map_loaded();
                    SystemsSync::on_map_loaded();
                    GarageSync::on_map_loaded();
                    PartsSync::on_map_loaded();
                    TrunkSync::on_map_loaded();
                    ZoneTrace::on_map_loaded();
                    QuirkSync::on_map_loaded();
                    AnchorSync::on_map_loaded();
                    WeatherSync::on_map_loaded();
                    GateSync::on_map_loaded();
                    WorldItemSync::on_map_loaded();
                    LeechSync::on_map_loaded();
                    WorldSync::on_map_loaded();
                    UpgradeSync::on_map_loaded();
                    GarageUpgradeSync::on_map_loaded();
                },
                {false, true, STR("PacificDriveCoop"), STR("AutoSave")});
        ZoneTrace::install(g_net_config.role == Net::Role::Host);
        AnchorSync::install();
        LeechSync::install();
        Output::send<LogLevel::Verbose>(STR("[PacificDriveCoop] хуки: EngineTick {}, LoadMap {}\n"), m_tick_id ? STR("есть") : STR("НЕТ"),
                                        m_load_map_id ? STR("есть") : STR("НЕТ"));
    }

private:
    Hook::GlobalCallbackId m_tick_id{}, m_load_map_id{}, m_load_map_pre_id{};
};

extern "C"
{
    __declspec(dllexport) RC::CppUserModBase* start_mod()
    {
        // без пропуска лаунчера (запуск мимо него или «мод выключен» в лаунчере) — пустой мод: никаких хуков, сети и оверлея
        if (!LaunchGate::valid_now())
        {
            RC::Output::send<RC::LogLevel::Verbose>(STR("[PacificDriveCoop] no launcher pass (launch.token): the mod stays off\n"));
            return new RC::CppUserModBase();
        }
        return new PacificDriveCoop();
    }

    __declspec(dllexport) void uninstall_mod(RC::CppUserModBase* mod)
    {
        delete mod;
    }
}
