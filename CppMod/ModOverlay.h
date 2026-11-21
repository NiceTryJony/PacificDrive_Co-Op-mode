// Живые настройки coop.ini и надпись/этап входа Client — игровой поток
#pragma once
#include <string>

namespace LiveConfig
{
    void tick(); // раз в секунду: coop.ini изменился — применить то, что можно без перезапуска
} // namespace LiveConfig

namespace Overlay
{
    void on_map_loaded();
    const std::string& phase_ascii(); // status.txt phase=
    std::string stage_lines();        // status.txt in_world/stage/attempt
    std::wstring text();              // надпись поверх игры; пусто — не показывать
} // namespace Overlay
