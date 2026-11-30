// Этап 1 (спека, раздел 4): присутствие второго игрока — своя поза собеседнику и его марионетка у нас.
#pragma once
#include "Networking/Protocol.h"

namespace Presence
{
    void on_pose(const Coop::PoseBody& pose); // из сети (игровой поток)
    void on_hand(const std::string& tag, const std::string& mesh_path); // из сети: предмет в руке собеседника (путь меша, пусто — рука пуста)
    void on_gesture(uint8_t index);         // из сети: собеседник сделал жест (индекс Coop::GestureBody) — сыграть на кукле
    void debug_gesture(uint8_t index);      // отладка: то же, что on_gesture, без сети (команда gesture в Diag)
    bool debug_active();                    // включён фальшивый собеседник (puppet): колесо жестов работает без сети
    void on_map_loaded();                   // LoadMap post: старая марионетка ушла вместе с миром
    void tick(float delta_seconds, bool hand_fx, float hand_scale, bool is_host); // игровой поток; hand_fx — показывать работу предмета в руке собеседника (coop.ini)
    void set_driver_seat(float x, float y, float z, float yaw, float roll); // из coop.ini: место водителя driver_x/y/z, driver_yaw/roll (см, градусы; до первой посадки)
    void debug_puppet(int seat);              // отладка: фальшивый собеседник без сети; -2 выкл, -1 стоит рядом, 0/1 — заднее левое/правое, 2 — водитель
    void set_seated(bool seated);            // Client: посажен модом на заднее сиденье — в позе флаг «в машине»
    bool seated();                            // то же, что задали в set_seated
    const Coop::PoseBody* mate();             // последняя поза собеседника, nullptr — нет связи или поза старше StaleMs (для HUD)
} // namespace Presence
