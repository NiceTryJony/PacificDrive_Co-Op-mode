// Сейв зоны: ZoneSave (Host пишет и шлёт), ZoneLoad (Client грузит присланную), AutoSave (Host после затихания спавна).
// Вынесено из dllmain.cpp без изменений логики.
#include <DynamicOutput/DynamicOutput.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UObject.hpp>

#include "ZoneSaves.h"
#include "ModGlobals.h"
#include "Game/SaveInventory.h"
#include "Game/StatusOverlay.h"
#include "Game/UFunctionCall.h"
#include "Sync/LootSync.h"
#include "Sync/Notify.h"
#include "Sync/PassengerSaveSync.h"
#include "Sync/StatusFile.h"

#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <optional>

using namespace RC;
using namespace RC::Unreal;

// ZoneSave: Host сохраняет текущую зону штатным UBaseSaveGameManager::SaveGame (как при выходе в меню: "SAVE V4: Map").
// Этап 0 — проверить, что вызов из мода пишет полную сцену; дальше этот файл уйдёт клиенту по ENet.
namespace ZoneSave
{
    constexpr uint8_t SaveTypeManual = 1; // ESaveType::MANUAL
    std::atomic<bool> g_requested{false};
    std::atomic<uint64_t> g_connect_ms{0}; // момент подключения (steady_clock, мс) — нулевая точка лога [Timeline]
    uint64_t since_connect()
    {
        auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        auto t0 = g_connect_ms.load();
        return t0 ? now - t0 : 0;
    }
    bool g_waiting = false;
    int32_t g_slot = -1;
    const std::filesystem::path CoopDir = L"ue4ss/Mods/PacificDriveCoop/coop"; // рабочая папка игры — Binaries/Win64
    const std::filesystem::path ZoneFile = CoopDir / "zone.sav";

    UObject* manager() { return UObjectGlobals::FindFirstOf(STR("BaseSaveGameManager")); }

    std::filesystem::path slot_path(int32_t slot)
    {
        const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
        return std::filesystem::path(local ? local : L"") / std::format(L"PenDriverPro/Saved/SaveGames/odsave{}.sav", slot);
    }

    // Запись через временный файл и rename: вылет посреди записи не оставит битый файл (слот игры, zone.sav)
    bool write_atomic(const std::filesystem::path& path, const uint8_t* data, size_t size)
    {
        auto tmp = path;
        tmp += L".tmp";
        std::error_code ec;
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
            out.flush();
            if (!out) { out.close(); std::filesystem::remove(tmp, ec); return false; }
        }
        std::filesystem::rename(tmp, path, ec); // на Windows заменяет существующий файл
        if (ec) std::filesystem::remove(tmp, ec);
        return !ec;
    }

    // Файл целиком одним read: istreambuf_iterator по байту на ~10 МБ сейве заметно тормозит игровой поток
    std::vector<uint8_t> read_all(const std::filesystem::path& path)
    {
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) return {};
        auto size = static_cast<std::streamoff>(f.tellg());
        if (size <= 0) return {};
        std::vector<uint8_t> data(static_cast<size_t>(size));
        f.seekg(0);
        f.read(reinterpret_cast<char*>(data.data()), size);
        if (!f) data.clear();
        return data;
    }

    bool copy_atomic(const std::filesystem::path& from, const std::filesystem::path& to)
    {
        auto tmp = to;
        tmp += L".tmp";
        std::error_code ec;
        if (!std::filesystem::copy_file(from, tmp, std::filesystem::copy_options::overwrite_existing, ec) || ec) return false;
        std::filesystem::rename(tmp, to, ec);
        if (ec) std::filesystem::remove(tmp, ec);
        return !ec;
    }

    void save()
    {
        auto* mgr = manager();
        auto* slot = mgr ? mgr->GetValuePtrByPropertyNameInChain<int32_t>(STR("CurrentSaveSlot")) : nullptr;
        UFunctionCall fn(mgr, STR("SaveGame"));
        auto* p_slot = fn ? fn.param<int32_t>(STR("Slot")) : nullptr;
        auto* p_type = fn ? fn.param<uint8_t>(STR("SaveGameType")) : nullptr;
        if (!slot || !p_slot || !p_type)
        {
            Output::send<LogLevel::Error>(STR("[ZoneSave] нет BaseSaveGameManager/SaveGame/параметров — сохранение НЕ вызвано\n"));
            return;
        }
        // Содержимое ящиков «при открытии» — разыграть до сейва, иначе у Client оно будет своё (docs/design/DECISIONS.md)
        if (g_net_config.role == Net::Role::Host) LootSync::preroll_containers();
        // Пишем в текущий слот игрока — ровно то же, что делает игра при выходе в меню
        *p_slot = g_slot = *slot;
        *p_type = SaveTypeManual;
        Output::send<LogLevel::Verbose>(STR("[Timeline] +{} мс: SaveGame вызывается\n"), since_connect());
        fn.call();
        g_waiting = true;
        Output::send<LogLevel::Verbose>(STR("[ZoneSave] SaveGame(slot={}) вызван, ждём конца асинхронной записи\n"), g_slot);
    }

    bool async_save_in_progress()
    {
        UFunctionCall fn(manager(), STR("IsAsyncSaveInProgress"));
        auto* ret = fn ? fn.param<bool>(STR("ReturnValue")) : nullptr;
        if (!ret) return false;
        fn.call();
        return *ret;
    }

    // Игровой поток (EngineTick): UFunction вызываем только отсюда, не из потока клавиш UE4SS
    void tick()
    {
        if (g_requested.exchange(false)) save();
        if (!g_waiting || async_save_in_progress()) return;
        g_waiting = false;
        std::error_code ec;
        auto path = slot_path(g_slot);
        auto size = std::filesystem::file_size(path, ec);
        Output::send<LogLevel::Verbose>(STR("[ZoneSave] готово: {} ({} байт){}\n"), path.wstring(), ec ? 0 : size, ec ? STR(" — ФАЙЛ НЕ НАЙДЕН") : STR(""));
        if (ec) return;
        // Копия в папку мода — для ручного F11 на этом же ПК и для отладки
        std::filesystem::create_directories(CoopDir, ec);
        bool copied = copy_atomic(path, ZoneFile);
        Output::send<LogLevel::Verbose>(STR("[ZoneSave] копия: {}{}\n"), ZoneFile.wstring(), copied ? STR("") : STR(" — ОШИБКА КОПИРОВАНИЯ"));
        Output::send<LogLevel::Verbose>(STR("[Timeline] +{} мс: сейв зоны записан, отправляю\n"), since_connect());
        StatusFile::mark_world_saved();
        if (Net::connected())
        {
            Net::send_zone_save(read_all(path), g_net_events);
        }
    }
} // namespace ZoneSave

// ZoneLoad: роль клиента — загрузить зону из полученного файла (сейчас coop/zone.sav) штатным UserLoadGame.
namespace ZoneLoad
{
    constexpr uint8_t PlayModeStory = 1;    // EGamePlayMode::STORY
    constexpr int32_t MainFileNotBackup = -1; // BackupVersion < 0 → основной файл слота (дизассемблер exe+0x1038000)
    constexpr int32_t FirstSlot = 1, LastSlot = 9; // имя слота строится только для 1..9 (exe+0x106D770), 0 = служебный odsave_scratch
    const std::filesystem::path SlotFile = ZoneSave::CoopDir / "slot.txt";
    std::atomic<bool> g_requested{false};
    std::atomic<uint64_t> g_loading_since_ms{0}; // UserLoadGame вызван, карта ещё не загрузилась (надпись поверх игры); 0 — нет

    uint64_t now_ms()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Слот из slot.txt без побочных эффектов; 0 — кооп-слот ещё не назначен
    int32_t current_slot()
    {
        int32_t slot = 0;
        if (std::ifstream in(SlotFile); !(in >> slot)) slot = 0; // нет файла или не число
        return slot >= FirstSlot && slot <= LastSlot ? slot : 0;
    }

    // Файл кооп-слота или пустой путь, если слот не назначен — для PassengerSaveSync
    std::filesystem::path current_slot_file()
    {
        int32_t slot = current_slot();
        return slot ? ZoneSave::slot_path(slot) : std::filesystem::path{};
    }

    // Кооп-слот: записанный в slot.txt, иначе первый свободный — чужой сейв не затираем никогда
    int32_t coop_slot()
    {
        if (int32_t existing = current_slot()) return existing;
        for (int32_t slot = FirstSlot; slot <= LastSlot; ++slot)
        {
            if (std::filesystem::exists(ZoneSave::slot_path(slot))) continue;
            if (std::ofstream out(SlotFile); out << slot << '\n')
                return slot;
            return 0;
        }
        return 0;
    }

    std::vector<uint8_t> read_file(const std::filesystem::path& path) { return ZoneSave::read_all(path); }

    std::wstring from_utf8(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())).wstring(); }

    // zone.sav с инвентарём из текущего файла кооп-слота; пусто — переноса нет (слота ещё нет или ошибка)
    std::vector<uint8_t> zone_with_own_inventory(int32_t slot)
    {
        auto own = read_file(ZoneSave::slot_path(slot));
        auto zone = read_file(ZoneSave::ZoneFile);
        if (own.empty()) // другой ПК или слот удалён — берём копию, которую хранит Host (PassengerSaveSync)
        {
            own = read_file(PassengerSaveSync::stored_file());
            if (!own.empty()) Output::send<LogLevel::Verbose>(STR("[ZoneLoad] своего сейва в слоте {} нет — инвентарь из копии, которую хранит Host\n"), slot);
        }
        if (own.empty())
        {
            Output::send<LogLevel::Verbose>(STR("[ZoneLoad] своего сейва в слоте {} нет — инвентарь из присланной зоны\n"), slot);
            return {};
        }
        std::string error;
        std::vector<std::string> warnings;
        auto started = std::chrono::steady_clock::now();
        auto merged = SaveInventory::transfer_files(own, zone, error, warnings);
        if (!merged)
        {
            Output::send<LogLevel::Error>(STR("[ZoneLoad] перенос своего инвентаря НЕ выполнен ({}) — грузим зону как есть\n"), from_utf8(error));
            return {};
        }
        for (auto& w : warnings) Output::send<LogLevel::Warning>(STR("[ZoneLoad] {}\n"), from_utf8(w));
        Output::send<LogLevel::Verbose>(STR("[ZoneLoad] свой инвентарь из слота {} перенесён в присланную зону ({} мс)\n"), slot,
                                        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
        return std::move(*merged);
    }

    void load()
    {
        int32_t slot = coop_slot();
        if (!slot)
        {
            Output::send<LogLevel::Error>(STR("[ZoneLoad] нет свободного слота 1..9 под кооп — освободите слот в игре\n"));
            return;
        }
        if (!std::filesystem::exists(ZoneSave::ZoneFile))
        {
            Output::send<LogLevel::Error>(STR("[ZoneLoad] нет {} — нечего загружать\n"), ZoneSave::ZoneFile.wstring());
            return;
        }
        // Свой инвентарь: берём из кооп-слота Client до его удаления и переносим в присланную зону (docs/design/DECISIONS.md 2026-10-30).
        // Любая ошибка — грузим зону как есть: зона важнее инвентаря
        std::vector<uint8_t> merged = zone_with_own_inventory(slot);

        // Игра держит прочитанные слоты в памяти (меню читает все): без удаления слота подменённый файл игнорируется и
        // грузится старая зона (тест 2026-10-27). Слот наш (coop/slot.txt) — удалить можно
        UFunctionCall delete_slot(ZoneSave::manager(), STR("DeleteGame"));
        auto* d_slot = delete_slot ? delete_slot.param<int32_t>(STR("Slot")) : nullptr;
        auto* d_backups = delete_slot ? delete_slot.param<bool>(STR("bDeleteBackups")) : nullptr;
        if (d_slot && d_backups)
        {
            *d_slot = slot;
            *d_backups = true;
            delete_slot.call();
        }
        bool written = !merged.empty() ? ZoneSave::write_atomic(ZoneSave::slot_path(slot), merged.data(), merged.size()) : ZoneSave::copy_atomic(ZoneSave::ZoneFile, ZoneSave::slot_path(slot));
        if (!written || !std::filesystem::exists(ZoneSave::slot_path(slot)))
        {
            Output::send<LogLevel::Error>(STR("[ZoneLoad] не удалось скопировать {} в слот {} (нет файла? сначала F10)\n"), ZoneSave::ZoneFile.wstring(), slot);
            return;
        }
        auto* mgr = ZoneSave::manager();
        // Игра кэширует метаданные слотов — после подмены файла кэш устарел
        UFunctionCall invalidate(mgr, STR("InvalidateMetadataCacheSlot"));
        if (auto* p = invalidate ? invalidate.param<int32_t>(STR("Slot")) : nullptr)
        {
            *p = slot;
            invalidate.call();
        }
        UFunctionCall fn(mgr, STR("UserLoadGame"));
        auto* p_slot = fn ? fn.param<int32_t>(STR("Slot")) : nullptr;
        auto* p_mode = fn ? fn.param<uint8_t>(STR("Mode")) : nullptr;
        auto* p_backup = fn ? fn.param<int32_t>(STR("BackupVersion")) : nullptr;
        if (!p_slot || !p_mode || !p_backup)
        {
            Output::send<LogLevel::Error>(STR("[ZoneLoad] нет UserLoadGame/параметров — загрузка НЕ вызвана\n"));
            return;
        }
        *p_slot = slot;
        *p_mode = PlayModeStory;
        *p_backup = MainFileNotBackup;
        // Загрузка уровня блокирует игровой поток ~10 с — надпись поднимаем до вызова (окно живёт в своём потоке)
        g_loading_since_ms = now_ms();
        if (g_net_config.status_overlay) StatusOverlay::set(L"Co-op: loading the host's world - please wait...");
        Output::send<LogLevel::Verbose>(STR("[Timeline] +{} мс: UserLoadGame вызывается\n"), ZoneSave::since_connect());
        fn.call();
        Output::send<LogLevel::Verbose>(STR("[Timeline] +{} мс: UserLoadGame вернулся\n"), ZoneSave::since_connect());
        auto* ret = fn.param<bool>(STR("ReturnValue"));
        if (ret && !*ret) g_loading_since_ms = 0; // игра отказала — карта грузиться не будет
        Output::send<LogLevel::Verbose>(STR("[ZoneLoad] UserLoadGame(slot={}) → {}\n"), slot, ret ? (*ret ? STR("true") : STR("false")) : STR("?"));
    }

    // Загрузка мира, пока игра ещё стартует (меню не создано), ломает HUD игры и мода. Готово: главное меню простояло MenuSettleMs
    // или мы уже в игровой карте (повторная загрузка по Ctrl+F11 и смена зоны)
    bool game_ready()
    {
        constexpr uint64_t MenuSettleMs = 3000;
        static uint64_t menu_seen_ms = 0;
        if (UObjectGlobals::FindFirstOf(STR("BaseCharacter"))) return true;
        if (!UObjectGlobals::FindFirstOf(STR("BP_MainMenu_PlayerController_C")))
        {
            menu_seen_ms = 0;
            return false;
        }
        if (!menu_seen_ms) menu_seen_ms = now_ms();
        return now_ms() - menu_seen_ms >= MenuSettleMs;
    }

    void tick()
    {
        // Ждём ответ Host-а про сохранённый инвентарь (не дольше 20 с): иначе зона загрузится с чужим инвентарём и затрёт слот
        if (PassengerSaveSync::restore_pending() || !g_requested) return;
        static bool logged = false;
        if (!game_ready())
        {
            if (!std::exchange(logged, true)) Output::send<LogLevel::Verbose>(STR("[ZoneLoad] игра ещё запускается (меню не готово) — зону Host-а загружу после меню\n"));
            return;
        }
        logged = false;
        if (g_requested.exchange(false)) load();
    }
} // namespace ZoneLoad

// AutoSave: Host после каждой загрузки карты ждёт, пока спавн (USpawnHistory::IsSpawnSystemRunning) затихнет, и один раз
// сохраняет и шлёт клиенту. Спавн амортизирован и идёт секунды после загрузки — сохраняться раньше нельзя (docs/archive/SEED_SYNC.md).
// Зона из сейва (продолжение заезда) спавна не запускает вовсе — поэтому критерий «тихо N опросов», а не «спавн закончился».
// Гараж тоже отправляется: клиент получает тот же гараж (SessionStart, docs/sync/SAVES.md).
namespace AutoSave
{
    constexpr uint64_t PollMs = 500, MinAfterLoadMs = 3000;
    int quiet_polls_needed() { return (std::max)(2, static_cast<int>(g_net_config.autosave_quiet_s * 2.f + 0.5f)); } // опрос раз в 500 мс; coop.ini: autosave_quiet_s
    std::atomic<bool> g_map_loaded{false};
    bool g_waiting_quiet = false, g_zone_ready = false, g_error_logged = false;
    int g_quiet_polls = 0;
    uint64_t g_last_poll_ms = 0, g_map_loaded_ms = 0;

    std::optional<bool> spawn_running(UObject* world_context)
    {
        auto* cdo = UObjectGlobals::StaticFindObject<UObject*>(nullptr, nullptr, STR("/Script/PenDriverPro.Default__SpawnHistory"));
        UFunctionCall fn(cdo, STR("IsSpawnSystemRunning"));
        auto* ctx = fn ? fn.param<UObject*>(STR("WorldContextObject")) : nullptr;
        auto* ret = fn ? fn.param<bool>(STR("ReturnValue")) : nullptr;
        if (!ctx || !ret) return std::nullopt;
        *ctx = world_context;
        fn.call();
        return *ret;
    }

    void tick()
    {
        using namespace std::chrono;
        uint64_t now = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
        if (g_net_config.role != Net::Role::Host) return;
        if (!g_net_config.autosave) // выключено: сохранять и слать зону только по Ctrl+F10
        {
            g_map_loaded = false, g_waiting_quiet = false;
            return;
        }
        if (g_map_loaded.exchange(false))
        {
            g_map_loaded_ms = now;
            g_waiting_quiet = true;
            g_zone_ready = false;
            g_quiet_polls = 0;
        }
        if (!g_waiting_quiet || now - g_last_poll_ms < PollMs || now - g_map_loaded_ms < MinAfterLoadMs) return;
        g_last_poll_ms = now;
        auto* character = UObjectGlobals::FindFirstOf(STR("BaseCharacter")); // любой актор мира годится как WorldContext; в меню его нет
        if (!character) return;
        auto running = spawn_running(character);
        if (!running)
        {
            if (!g_error_logged) Output::send<LogLevel::Error>(STR("[AutoSave] нет SpawnHistory::IsSpawnSystemRunning — автосохранение выключено, есть Ctrl+F10\n"));
            g_error_logged = true;
            return;
        }
        if (*running)
        {
            if (g_quiet_polls >= 0) Output::send<LogLevel::Verbose>(STR("[AutoSave] спавн зоны идёт...\n"));
            g_quiet_polls = -1; // лог один раз за цикл спавна
            return;
        }
        if (++g_quiet_polls < quiet_polls_needed()) return;
        g_waiting_quiet = false;
        g_zone_ready = true;
        Output::send<LogLevel::Verbose>(STR("[AutoSave] карта готова{}\n"), Net::connected() ? STR(" — сохраняю и отправляю") : STR(", клиента нет — отправлю при подключении"));
        if (Net::connected())
        {
            ZoneSave::g_requested = true;
            Notify::push(Notify::Kind::Info, "World saved and sent to your passenger");
        }
    }

    void on_client_connected()
    {
        if (g_zone_ready) ZoneSave::g_requested = true;
    }
} // namespace AutoSave
