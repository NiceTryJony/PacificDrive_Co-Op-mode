// Таблица жестов колеса: страницы по 4 плитки. Без Unreal-заголовков — подключается откуда угодно.
// Новый жест: строка в Pages (или новая Page), клип в паке PDCoop_P.pak, иконка Assets/hud_i_<icon>.png.
#pragma once
#include <cstdint>

namespace GestureDefs
{
    constexpr int PerPage = 4;           // плиток на странице: 0 верх-лево, 1 верх-право, 2 низ-лево, 3 низ-право
    struct Item { const char* label; const char* icon; const char* clip; }; // label "" — пустая плитка (не выбирается); icon — имя файла hud_i_<icon>.png; clip — путь ассета в паке
    struct Page { const char* name; Item items[PerPage]; };
    inline constexpr Page Pages[] = { {"Gestures", { {"Wave","wave","/Game/PDCoop/Anims/PD_Waving.PD_Waving"}, {"Wave 2","wave2","/Game/PDCoop/Anims/PD_Waving_2.PD_Waving_2"}, {"Point","point","/Game/PDCoop/Anims/PD_Pointing.PD_Pointing"}, {"Point 2","point2","/Game/PDCoop/Anims/PD_Pointing_2.PD_Pointing_2"} }} };
    constexpr int PageCount = static_cast<int>(sizeof(Pages) / sizeof(Pages[0]));
    constexpr int Total = PageCount * PerPage;   // id жеста = страница*PerPage + плитка (0..Total-1)

    // Запись по id; nullptr — id вне 0..Total-1 или плитка пустая
    inline const Item* item(int id)
    {
        if (id < 0 || id >= Total) return nullptr;
        const Item* it = &Pages[id / PerPage].items[id % PerPage];
        return it->label && *it->label ? it : nullptr;
    }
} // namespace GestureDefs
