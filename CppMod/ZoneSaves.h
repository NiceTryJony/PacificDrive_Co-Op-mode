// Сейв зоны: ZoneSave (Host), ZoneLoad (Client), AutoSave (Host). Всё, кроме флагов g_requested/g_map_loaded, — игровой поток
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace ZoneSave
{
    extern std::atomic<bool> g_requested;      // Ctrl+F10 или AutoSave: сохранить и отправить
    extern std::atomic<uint64_t> g_connect_ms; // момент подключения — нулевая точка лога [Timeline]
    extern const std::filesystem::path CoopDir; // ue4ss/Mods/PacificDriveCoop/coop
    extern const std::filesystem::path ZoneFile; // CoopDir/zone.sav

    uint64_t since_connect();
    bool write_atomic(const std::filesystem::path& path, const uint8_t* data, size_t size);
    void tick();
} // namespace ZoneSave

namespace ZoneLoad
{
    extern std::atomic<bool> g_requested;            // Ctrl+F11 или получена зона
    extern std::atomic<uint64_t> g_loading_since_ms; // UserLoadGame вызван, карта ещё не загрузилась; 0 — нет

    uint64_t now_ms();
    std::filesystem::path current_slot_file(); // пусто — кооп-слот не назначен
    void tick();
} // namespace ZoneLoad

namespace AutoSave
{
    extern std::atomic<bool> g_map_loaded;
    void tick();
    void on_client_connected();
} // namespace AutoSave
