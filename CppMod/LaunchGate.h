#pragma once
// Пропуск лаунчера: без launch.token мод в игре спит (ни хуков, ни сети, ни оверлея).
// Лаунчер пишет в файл секунды с 1970 г. перед запуском игры; пропуск живёт 10 минут до старта игры (обновление Steam и т.п.).
// Мод файл не удаляет: его читают C++ и Lua моды и два окна игры на одном ПК; устаревший пропуск просто истекает.
#include <chrono>
#include <filesystem>
#include <fstream>

namespace LaunchGate
{
    constexpr long long WindowSec = 600;
    constexpr long long FutureSec = 60; // токен «из будущего» (часы были сбиты) не принимаем

    // shortcut: сравниваем со временем загрузки мода, а не старта процесса (разница секунды), хватает для окна в 10 минут
    inline bool valid(const std::filesystem::path& token, long long now_sec)
    {
        std::ifstream in(token);
        long long t = 0;
        return in >> t && t >= now_sec - WindowSec && t <= now_sec + FutureSec;
    }

    // Пропуск ищется от рабочей папки процесса: при старте мода это ещё корень игры (PenDriverPro.exe — из Steam и из лаунчера — запускает
    // Shipping с папкой корня), а Binaries/Win64 игра делает рабочей позже. Из-за этого 2026-11-21 мод молча спал у обоих при живом пропуске.
    // shortcut: два известных случая рабочей папки, а не путь от exe (windows.h конфликтует с заголовками UE4SS в dllmain); ярлык с другой папкой — не найдёт
    inline bool valid_now()
    {
        auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        for (const wchar_t* path : {L"PenDriverPro/Binaries/Win64/ue4ss/Mods/PacificDriveCoop/launch.token", L"ue4ss/Mods/PacificDriveCoop/launch.token"})
            if (std::filesystem::exists(path)) return valid(path, now);
        return false;
    }
}
