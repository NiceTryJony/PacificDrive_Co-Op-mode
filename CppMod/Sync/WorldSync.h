// Реестр объектов зоны (docs/sync/WORLD_REGISTRY.md, ARCH_PLAN В5): объект «из сейва» опознаётся по классу и позиции при первом появлении,
// его состояние (1 байт) ходит общим пакетом WorldState. Пилот — плазменный генератор (сломан); старая логика генератора
// в AnchorSync выключается, пока включён этот модуль (coop.ini world_sync=1, по умолчанию)
#pragma once
#include <cstddef>
#include <cstdint>

namespace WorldSync
{
    void install(bool enabled); // один раз при старте: подписка на пакет и хуки BeginPlay/EndPlay
    void uninstall();
    bool enabled();
    void tick(bool is_host);
    void on_map_loading(); // LoadMap Pre
    void on_map_loaded();  // LoadMap Post: Client после паузы попросит у Host состояние зоны (WorldHello)
    void on_hello(const uint8_t* body, size_t size); // Net::on(Coop::WorldHello), Host
    void on_state(const uint8_t* body, size_t size); // Net::on(Coop::WorldState)
} // namespace WorldSync
