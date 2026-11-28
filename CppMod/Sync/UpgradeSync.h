// Улучшения «верстака изобретений» (граф исследований, docs/recon/reference/car.md «Верстак изобретений»): состояние — BP_InventionUnlockState_C
// (открытые и купленные узлы графа). Host раз в 2 с опрашивает узлы и шлёт список «имя:флаги» при изменении (и раз в 10 с); Client доводит свои
// узлы до того же: UnlockNode — открыть, MarkAsPurchased — купить. Только добавление: у Client ничего не снимаем. Игра сама ставит апгрейд гаража
// (K2_OnNodeUnlocked → SyncGarageInstall).
#pragma once
#include <cstddef>
#include <cstdint>

namespace UpgradeSync
{
    void install(); // Net::on(Coop::UpgradeNodes)
    void tick(bool is_host);
    void on_map_loaded();
    void on_nodes(const uint8_t* body, size_t size); // Client: список «имя:флаги» от Host (флаги: 1 — открыт, 2 — куплен)
} // namespace UpgradeSync
