// Установленные улучшения станций гаража (docs/recon/reference/car.md «Станции гаража»): станция — актёр BP_GarageInstallation_Spawner_C на уровне,
// «установлено» = статус-эффект UP_Garage_*_C на предмете его слота. Host раз в 2 с читает эффекты станций из списка Stations (пока только шкафчики
// деталей — BP_GarageStation_PartStorage*) и шлёт «актёр|эффект;эффект»; Client вызывает у своей станции InstallSpecificUpgrade для недостающих.
// Только добавление; остальные станции — по одной, после проверки на двух ПК.
#pragma once
#include <cstddef>
#include <cstdint>

namespace GarageUpgradeSync
{
    void install(); // Net::on(Coop::GarageUpgrades)
    void tick(bool is_host);
    void on_map_loaded();
    void on_upgrades(const uint8_t* body, size_t size); // Client: слово Host-а
} // namespace GarageUpgradeSync
