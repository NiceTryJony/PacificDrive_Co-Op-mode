// Колесо жестов: зажать клавишу — камера замирает, мышь выбирает плитку (4 на странице), стрелки листают страницы, отпустил — жест уходит собеседнику. Игровой поток.
// Без Unreal-заголовков — подключается откуда угодно.
#pragma once
#include <string>

namespace GestureWheel
{
    void tick(float delta_seconds);         // игровой поток, каждый кадр; delta — для времени зажатия клавиши
    void on_map_loaded();                   // LoadMap post и выгрузка мода: колесо закрыто, камера свободна
    void set_key(const std::string& name);  // клавиша из coop.ini (gesture_key): A–Z, 0–9, F1–F12; неверное имя — J
    void debug_wheel(int what);             // отладка (команда wheel в Diag): только файл wheel.txt; -2 закрыть, -1 открыть без сектора, 0..3 открыть с сектором
    void debug_page(int page);              // отладка (команда wheel page в Diag): страница колеса 0..PageCount-1, файл пишется сразу
} // namespace GestureWheel
