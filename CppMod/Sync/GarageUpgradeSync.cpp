#include "GarageUpgradeSync.h"

#include <DynamicOutput/DynamicOutput.hpp>

#include "Game/Cached.h"
#include "Game/Items.h"
#include "Game/UFunctionCall.h"
#include "Networking/Net.h"

#include <algorithm>
#include <map>
#include <string>
#include <vector>

using namespace RC;
using namespace RC::Unreal;

namespace GarageUpgradeSync
{
    namespace
    {
        constexpr uint64_t PollMs = 2000, SettleMs = 5000, ResendMs = 10'000;
        constexpr int MaxAttempts = 3;
        // Станции, которые синхронизируем (префикс имени актёра). Расширять по одной после проверки на двух ПК
        constexpr const char* Stations[] = {"BP_GarageStation_PartStorage"};

        using RC::Unreal::Cached::now_ms;

        uint64_t g_loaded_ms = 0, g_last_poll_ms = 0, g_sent_ms = 0;
        std::string g_sent = "\x01"; // Host: что уже отправлено (заведомо не список)
        std::map<std::string, std::vector<std::string>> g_want; // Client: актёр → эффекты Host-а, ещё не применённые
        std::map<std::string, int> g_attempts;
        Cached::All g_spawners{STR("BP_GarageInstallation_Spawner_C")};

        bool watched(const std::string& name)
        {
            for (auto* prefix : Stations)
                if (name.starts_with(prefix)) return true;
            return false;
        }

        std::string name_of(UObject* actor) { return Items::narrow(actor->GetNamePrivate().ToString()); }

        // Станции уровня (не копии из /Engine/Transient) из списка
        std::map<std::string, UObject*> stations()
        {
            std::map<std::string, UObject*> out;
            for (auto* actor : g_spawners.get(PollMs))
            {
                if (!actor) continue;
                if (Items::narrow(actor->GetFullName()).find("/Engine/Transient") != std::string::npos) continue;
                auto name = name_of(actor);
                if (watched(name)) out[name] = actor;
            }
            return out;
        }

        // Предмет станции — первый в слоте её SlotScene; nullptr — улучшений ещё нет
        UObject* item_of(UObject* spawner)
        {
            auto** scene = property<UObject*>(spawner, STR("SlotScene"));
            auto** slot = scene && *scene ? property<UObject*>(*scene, STR("ItemSlot")) : nullptr;
            if (!slot || !*slot) return nullptr;
            auto items = Items::items_of(*slot);
            return items.Num > 0 ? items.Data[0] : nullptr;
        }

        std::vector<std::string> upgrades_of(UObject* spawner)
        {
            std::vector<std::string> out;
            for (auto& path : Items::effects_of(item_of(spawner)))
                if (path.find("UP_Garage_") != std::string::npos) out.push_back(path);
            return out;
        }

        void host_tick(uint64_t now)
        {
            std::string mine;
            for (auto& [name, actor] : stations())
            {
                auto list = upgrades_of(actor);
                if (list.empty()) continue;
                mine += name + '|';
                for (size_t i = 0; i < list.size(); ++i) mine += (i ? ";" : "") + list[i];
                mine += '\n';
            }
            if (mine == g_sent && now - g_sent_ms < ResendMs) return;
            if (mine.empty()) return;
            if (mine != g_sent) Output::send<LogLevel::Verbose>(STR("[GarageUpgrade] станций с улучшениями: {} → отправляю\n"), std::count(mine.begin(), mine.end(), '\n'));
            g_sent = mine;
            g_sent_ms = now;
            Net::send(Coop::GarageUpgrades, std::vector<uint8_t>(mine.begin(), mine.end()), static_cast<uint64_t>(Coop::GarageUpgrades));
        }

        void install_upgrade(UObject* spawner, const std::string& path, const std::string& name)
        {
            UObject* cls = Items::find_or_load(path);
            UFunctionCall fn(spawner, STR("InstallSpecificUpgrade"));
            auto* p_class = fn ? fn.param<UObject*>(STR("Upgrade")) : nullptr;
            auto* p_quiet = fn ? fn.param<bool>(STR("Suppress Build VFX")) : nullptr;
            if (!cls || !p_class || !p_quiet)
            {
                Output::send<LogLevel::Warning>(STR("[GarageUpgrade] {}: не поставить {} — класс {}, InstallSpecificUpgrade {}\n"), Items::wide(name), Items::wide(path.substr(path.rfind('.') + 1)),
                                                cls ? STR("есть") : STR("НЕ ЗАГРУЖЕН"), p_class && p_quiet ? STR("есть") : STR("НЕТ"));
                return;
            }
            *p_class = cls;
            *p_quiet = false; // как при обычной установке игрока: видна сборка
            fn.call();
            Output::send<LogLevel::Verbose>(STR("[GarageUpgrade] {}: поставлено {} (слово Host-а)\n"), Items::wide(name), Items::wide(path.substr(path.rfind('.') + 1)));
        }

        void client_tick()
        {
            if (g_want.empty()) return;
            auto found = stations();
            for (auto it = g_want.begin(); it != g_want.end();)
            {
                auto station = found.find(it->first);
                if (station == found.end()) // станции у нас нет (другая версия карты) — не ждём
                {
                    it = g_want.erase(it);
                    continue;
                }
                auto have = upgrades_of(station->second);
                std::vector<std::string> missing;
                for (auto& path : it->second)
                    if (std::find(have.begin(), have.end(), path) == have.end()) missing.push_back(path);
                if (missing.empty())
                {
                    g_attempts.erase(it->first);
                    it = g_want.erase(it);
                    continue;
                }
                if (++g_attempts[it->first] > MaxAttempts)
                {
                    Output::send<LogLevel::Warning>(STR("[GarageUpgrade] {}: улучшения не встали за {} опросов — оставляю как есть\n"), Items::wide(it->first), MaxAttempts);
                    g_attempts.erase(it->first);
                    it = g_want.erase(it);
                    continue;
                }
                for (auto& path : missing) install_upgrade(station->second, path, it->first);
                ++it; // итог проверит следующий опрос
            }
        }
    } // namespace

    void install() { Net::on(Coop::GarageUpgrades, on_upgrades); }

    void on_map_loaded()
    {
        g_loaded_ms = now_ms();
        g_sent = "\x01";
    }

    void on_upgrades(const uint8_t* body, size_t size)
    {
        std::map<std::string, std::vector<std::string>> want;
        std::string text(reinterpret_cast<const char*>(body), size);
        size_t pos = 0;
        while (pos < text.size())
        {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            std::string line = text.substr(pos, end - pos);
            pos = end + 1;
            auto bar = line.find('|');
            if (bar == std::string::npos || bar == 0) continue;
            std::string name = line.substr(0, bar);
            if (!watched(name)) continue; // мусор из сети и станции вне списка в игру не передаём
            std::vector<std::string> list;
            size_t p = bar + 1;
            while (p <= line.size())
            {
                size_t semi = line.find(';', p);
                if (semi == std::string::npos) semi = line.size();
                std::string path = line.substr(p, semi - p);
                p = semi + 1;
                if (path.find("UP_Garage_") != std::string::npos) list.push_back(path);
            }
            if (!list.empty()) want[name] = std::move(list);
        }
        g_want = std::move(want);
        g_attempts.clear();
    }

    void tick(bool is_host)
    {
        if (!Net::connected()) return;
        uint64_t now = now_ms();
        if (now - g_last_poll_ms < PollMs || now - g_loaded_ms < SettleMs) return;
        g_last_poll_ms = now;
        is_host ? host_tick(now) : client_tick();
    }
} // namespace GarageUpgradeSync
