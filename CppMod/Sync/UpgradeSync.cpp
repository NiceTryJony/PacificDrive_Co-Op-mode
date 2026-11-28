#include "UpgradeSync.h"

#include <DynamicOutput/DynamicOutput.hpp>

#include "Game/Cached.h"
#include "Game/Items.h"
#include "Game/UFunctionCall.h"
#include "Networking/Net.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

using namespace RC;
using namespace RC::Unreal;

namespace UpgradeSync
{
    namespace
    {
        constexpr uint64_t PollMs = 2000, SettleMs = 5000, ResendMs = 10'000;
        constexpr int MaxAttempts = 3;
        constexpr uint8_t Unlocked = 1, Purchased = 2;

        using RC::Unreal::Cached::now_ms;

        uint64_t g_loaded_ms = 0, g_last_poll_ms = 0, g_sent_ms = 0;
        std::string g_sent = "\x01";       // Host: что уже отправлено (заведомо не список — первая отправка обязательна)
        std::map<std::string, uint8_t> g_want; // Client: слово Host-а, ещё не применённое
        int g_attempts = 0;

        UObject* unlock_state() { static Cached::First f{STR("BP_InventionUnlockState_C")}; return f.get(); }

        // Узлы первого (единственного в игре) графа исследований
        Items::RawArray graph_nodes(UObject* state)
        {
            auto* graphs = property<Items::RawArray>(state, STR("UnlockGraphs"));
            if (!graphs || !graphs->Data || graphs->Num < 1 || !graphs->Data[0]) return {};
            auto* nodes = property<Items::RawArray>(graphs->Data[0], STR("Nodes"));
            return nodes && nodes->Data ? *nodes : Items::RawArray{};
        }

        bool ask(UObject* state, const TCHAR* function, UObject* node)
        {
            UFunctionCall fn(state, function);
            auto* p_node = fn ? fn.param<UObject*>(STR("Node")) : nullptr;
            auto* ret = fn ? fn.param<bool>(STR("ReturnValue")) : nullptr;
            if (!p_node || !ret) return false;
            *p_node = node;
            fn.call();
            return *ret;
        }

        std::string name_of(UObject* node) { return Items::narrow(node->GetNamePrivate().ToString()); }

        bool is_upgrade(UObject* node) { return Items::narrow(node->GetClassPrivate()->GetNamePrivate().ToString()).find("Upgrade") != std::string::npos; }

        std::string read_state(UObject* state)
        {
            auto nodes = graph_nodes(state);
            std::string out;
            for (int32_t i = 0; i < nodes.Num; ++i)
            {
                UObject* node = nodes.Data[i];
                if (!node) continue;
                uint8_t flags = (ask(state, STR("IsNodeUnlocked"), node) ? Unlocked : 0) | (ask(state, STR("HasNodeBeenPurchased"), node) ? Purchased : 0);
                if (flags) out += name_of(node) + ':' + std::to_string(flags) + '\n';
            }
            return out;
        }

        void host_tick(UObject* state, uint64_t now)
        {
            std::string mine = read_state(state);
            if (mine == g_sent && now - g_sent_ms < ResendMs) return;
            if (mine.empty()) return; // граф не готов — пустой список Client-у не нужен
            if (mine != g_sent) Output::send<LogLevel::Verbose>(STR("[Upgrade] узлов с флагами: {} → отправляю\n"), std::count(mine.begin(), mine.end(), '\n'));
            g_sent = mine;
            g_sent_ms = now;
            Net::send(Coop::UpgradeNodes, std::vector<uint8_t>(mine.begin(), mine.end()), static_cast<uint64_t>(Coop::UpgradeNodes));
        }

        void client_tick(UObject* state)
        {
            if (g_want.empty()) return;
            auto nodes = graph_nodes(state);
            if (nodes.Num < 1) return; // граф ещё не загружен — слово Host-а подождёт
            bool pending = false;
            for (int32_t i = 0; i < nodes.Num; ++i)
            {
                UObject* node = nodes.Data[i];
                if (!node) continue;
                auto want = g_want.find(name_of(node));
                if (want == g_want.end()) continue;
                bool have_unlocked = ask(state, STR("IsNodeUnlocked"), node), have_purchased = ask(state, STR("HasNodeBeenPurchased"), node);
                if ((want->second & Unlocked) && !have_unlocked)
                {
                    UFunctionCall fn(state, STR("UnlockNode"));
                    auto* p_node = fn ? fn.param<UObject*>(STR("Node")) : nullptr;
                    auto* p_quiet = fn ? fn.param<bool>(STR("bSuppressEvents")) : nullptr;
                    if (p_node && p_quiet)
                    {
                        *p_node = node;
                        *p_quiet = !is_upgrade(node); // рецепты — тихо (без окон «новый рецепт»), апгрейды — с событиями: игра ставит их в гараж сама
                        fn.call();
                        Output::send<LogLevel::Verbose>(STR("[Upgrade] открыт узел {} (слово Host-а)\n"), Items::wide(name_of(node)));
                    }
                    pending = true; // итог проверит следующий опрос
                }
                if ((want->second & Purchased) && !have_purchased)
                {
                    UFunctionCall fn(state, STR("MarkAsPurchased"));
                    auto* p_node = fn ? fn.param<UObject*>(STR("Node")) : nullptr;
                    if (p_node)
                    {
                        *p_node = node;
                        fn.call();
                        Output::send<LogLevel::Verbose>(STR("[Upgrade] куплен узел {} (слово Host-а)\n"), Items::wide(name_of(node)));
                    }
                    pending = true;
                }
            }
            if (!pending) g_attempts = 0, g_want.clear();
            else if (++g_attempts >= MaxAttempts)
            {
                Output::send<LogLevel::Warning>(STR("[Upgrade] узлы не применились за {} опросов — оставляю как есть\n"), MaxAttempts);
                g_attempts = 0;
                g_want.clear();
            }
        }
    } // namespace

    void install() { Net::on(Coop::UpgradeNodes, on_nodes); }

    void on_map_loaded()
    {
        g_loaded_ms = now_ms();
        g_sent = "\x01"; // новая карта — Host пошлёт заново
    }

    void on_nodes(const uint8_t* body, size_t size)
    {
        std::map<std::string, uint8_t> want;
        std::string text(reinterpret_cast<const char*>(body), size);
        size_t pos = 0;
        while (pos < text.size())
        {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            std::string line = text.substr(pos, end - pos);
            pos = end + 1;
            auto colon = line.rfind(':');
            if (colon == std::string::npos || colon == 0) continue; // мусор из сети в игру не передаём
            int flags = std::atoi(line.c_str() + colon + 1);
            if (flags > 0 && flags <= (Unlocked | Purchased)) want[line.substr(0, colon)] = static_cast<uint8_t>(flags);
        }
        g_want = std::move(want);
        g_attempts = 0;
    }

    void tick(bool is_host)
    {
        if (!Net::connected()) return;
        uint64_t now = now_ms();
        if (now - g_last_poll_ms < PollMs || now - g_loaded_ms < SettleMs) return;
        g_last_poll_ms = now;
        UObject* state = unlock_state();
        if (!state) return; // меню/загрузка
        is_host ? host_tick(state, now) : client_tick(state);
    }
} // namespace UpgradeSync
