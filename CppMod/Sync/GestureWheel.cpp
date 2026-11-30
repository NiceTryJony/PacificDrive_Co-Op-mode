#include <DynamicOutput/DynamicOutput.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UFunction.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "GestureWheel.h"

#include "Game/Cached.h"
#include "Game/UFunctionCall.h"
#include "Networking/Net.h"
#include "Sync/GestureDefs.h"
#include "Sync/Presence.h"
#include "ZoneSaves.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cctype>
#include <format>
#include <fstream>

using namespace RC;
using namespace RC::Unreal;

namespace GestureWheel
{
    namespace
    {
        // проверить в игре: должно быть + вправо и + вверх
        constexpr float kSignX = 1, kSignY = 1;
        constexpr float HoldSec = 0.2f; // короче — короткое нажатие, колесо не открывается
        constexpr float MaxLen = 30;    // предел длины накопителя мыши
        constexpr float DeadLen = 8;    // внутри этого круга сектора нет (-1)
        constexpr int VkJ = 'J';        // клавиша по умолчанию

        int g_vk = VkJ;
        std::string g_warned_key;                    // неверное имя клавиши уже предупреждали
        bool g_axis_hooked = false;                  // хуки осей поставлены (или отказались, если нет AxisValue)
        uint64_t g_hook_retry_ms = 0;
        size_t g_axis_off[2] = {SIZE_MAX, SIZE_MAX}; // [0] мышь X (LookLeft/Right), [1] мышь Y (LookUp/Down): смещение AxisValue
        float g_raw[2] = {0, 0};                     // [0] X, [1] Y: сумма осей за кадр; хуки только прибавляют, tick забирает и обнуляет
        float g_hold_sec = 0;                        // сколько клавиша зажата подряд (окно игры в фокусе)
        bool g_open = false;
        float g_ax = 0, g_ay = 0;                    // накопитель мыши с открытия колеса (и со смены страницы)
        int g_sector = -1;                           // выбранная плитка текущей страницы, -1 — нет
        int g_page = 0;                              // страница колеса; static — помнится между открытиями, 0..PageCount-1
        bool g_left_prev = false, g_right_prev = false; // стрелки в прошлом кадре: листание по фронту нажатия

        // То, что показывает колесо (и что пишется в wheel.txt)
        struct View
        {
            int open;
            int page;
            int sector;
            bool operator==(const View&) const = default;
        };
        View g_written{-1, -1, -2}; // что последний раз записано в wheel.txt; open -1 — надо записать заново

        Cached::First g_pc{STR("PlayerController")}; // тот же поиск, что у DriveProbe (единственный контроллер игрока)

        float read_axis(UnrealScriptFunctionCallableContext& ctx, size_t offset)
        {
            return *reinterpret_cast<float*>(static_cast<uint8_t*>(ctx.TheStack.Locals()) + offset);
        }

        size_t axis_offset(UFunction* fn)
        {
            for (FProperty* p : TFieldRange<FProperty>(fn, EFieldIterationFlags::IncludeDeprecated))
                if (p->GetName() == STR("AxisValue")) return static_cast<size_t>(p->GetOffset_ForInternal());
            return SIZE_MAX;
        }

        // Хуки на осевые события контроллера (мышь идёт сюда и при заморозке камеры). Класс BP может появиться не сразу — повтор раз в секунду
        void ensure_axis_hooks(UObject* pc)
        {
            if (g_axis_hooked || !pc) return;
            uint64_t now = Cached::now_ms();
            if (now < g_hook_retry_ms) return;
            g_hook_retry_ms = now + 1000;
            // Имена из BP_PlayerController_MainCharacter (BPDecomp): слэш — часть имени функции, мышь даёт по одной функции на ось
            UFunction* fx = pc->GetFunctionByNameInChain(STR("InpAxisEvt_LookLeft/Right_K2Node_InputAxisEvent_6"));
            UFunction* fy = pc->GetFunctionByNameInChain(STR("InpAxisEvt_LookUp/Down_K2Node_InputAxisEvent_3"));
            if (!fx || !fy) return;
            g_axis_hooked = true; // дальше не повторяем, даже при неудаче
            g_axis_off[0] = axis_offset(fx);
            g_axis_off[1] = axis_offset(fy);
            if (g_axis_off[0] == SIZE_MAX || g_axis_off[1] == SIZE_MAX)
            {
                Output::send<LogLevel::Warning>(STR("[Gesture] у осевых событий контроллера нет параметра AxisValue — колесо не получит мышь\n"));
                return;
            }
            auto base = pc->GetClassPrivate()->GetPathName() + STR(":");
            UObjectGlobals::RegisterHook(base + STR("InpAxisEvt_LookLeft/Right_K2Node_InputAxisEvent_6"),
                                         [](UnrealScriptFunctionCallableContext& ctx, void*) { g_raw[0] += read_axis(ctx, g_axis_off[0]); },
                                         [](UnrealScriptFunctionCallableContext&, void*) {}, nullptr);
            UObjectGlobals::RegisterHook(base + STR("InpAxisEvt_LookUp/Down_K2Node_InputAxisEvent_3"),
                                         [](UnrealScriptFunctionCallableContext& ctx, void*) { g_raw[1] += read_axis(ctx, g_axis_off[1]); },
                                         [](UnrealScriptFunctionCallableContext&, void*) {}, nullptr);
            Output::send<LogLevel::Verbose>(STR("[Gesture] перехват осей мыши контроллера установлен\n"));
        }

        // Окно игры на переднем плане: клавиша в другом окне — как отпущенная
        bool game_focused()
        {
            HWND fg = GetForegroundWindow();
            if (!fg) return false;
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            return pid == GetCurrentProcessId();
        }

        bool key_down() { return (GetAsyncKeyState(g_vk) & 0x8000) != 0; }
        bool arrow_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

        // Имя клавиши → VK-код: A–Z и 0–9 совпадают с ASCII, F1–F12 = 0x70..0x7B; неверное имя — 0
        int vk_of(std::string name)
        {
            for (char& c : name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            if (name.size() == 1 && ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= '0' && name[0] <= '9'))) return name[0];
            if (name.size() >= 2 && name.size() <= 3 && name[0] == 'F' && name.find_first_not_of("0123456789", 1) == std::string::npos)
            {
                int n = std::atoi(name.c_str() + 1);
                if (n >= 1 && n <= 12) return 0x70 + n - 1;
            }
            return 0;
        }

        // Тот же признак «в машине», что в Presence::send_own_pose: сидит мод-посадкой или PercentInCar > 0.5
        bool on_foot(UObject* character)
        {
            if (!character || Presence::seated()) return false;
            auto* in_car = property<float>(character, STR("PercentInCar"));
            return !(in_car && *in_car > 0.5f);
        }

        // SetIgnoreLookInput на контроллере: true — камера стоит, false — свободна
        bool set_look(UObject* pc, bool ignore)
        {
            if (!pc) return false;
            UFunctionCall call(pc, STR("SetIgnoreLookInput"));
            auto* flag = call ? call.param<bool>(STR("bNewLookInput")) : nullptr;
            if (!flag) return false;
            *flag = ignore;
            call.call();
            return true;
        }

        // Сектор по накопителю: 0 — верх-лево, 1 — верх-право, 2 — низ-лево, 3 — низ-право (плитки 2x2 в hud.lua); -1 — мёртвая зона в центре.
        // Вверх — y > 0, вправо — x > 0 (знаки kSignX/kSignY); на самих осях выбор перескакивает между соседними плитками
        int sector_of(float x, float y)
        {
            if (std::hypot(x, y) < DeadLen) return -1;
            return (y > 0 ? 0 : 2) + (x > 0 ? 1 : 0);
        }

        // Плитка выбирается, только если на ней есть жест: пустая плитка и -1 дают -1
        int selectable(int sector)
        {
            return sector >= 0 && GestureDefs::item(g_page * GestureDefs::PerPage + sector) ? sector : -1;
        }

        const char* str(const char* s) { return s ? s : ""; } // плитка без записи в таблице — пустая подпись

        // Файл-контракт для HUD (hud.lua): открыто, страница, сектор и подписи/иконки плиток страницы. Целиком одним открытием
        void write_file(const View& v)
        {
            const GestureDefs::Page& page = GestureDefs::Pages[v.page];
            std::string text = std::format("open={}\npage={}\npages={}\npage_name={}\nsector={}\n", v.open, v.page, GestureDefs::PageCount, str(page.name), v.sector);
            for (int i = 0; i < GestureDefs::PerPage; ++i) text += std::format("t{}={}\n", i, str(page.items[i].label));
            for (int i = 0; i < GestureDefs::PerPage; ++i) text += std::format("i{}={}\n", i, str(page.items[i].icon));
            std::ofstream out(ZoneSave::CoopDir / "wheel.txt", std::ios::binary | std::ios::trunc);
            out << text;
        }

        // Пишем только при изменении open, страницы или сектора
        void write_state(int open, int sector)
        {
            View v{open, g_page, sector};
            if (v == g_written) return;
            g_written = v;
            write_file(v);
        }

        // released — клавиша отпущена в окне игры: тогда выбранная плитка уходит собеседнику
        void close_wheel(bool released)
        {
            if (released && g_sector >= 0)
            {
                int id = g_page * GestureDefs::PerPage + g_sector;
                if (GestureDefs::item(id))
                {
                    if (Net::connected()) Net::send_gesture(static_cast<uint8_t>(id));
                    else Presence::debug_gesture(static_cast<uint8_t>(id)); // без сети — только в отладке с фальшивой куклой (puppet)
                }
            }
            set_look(g_pc.get(), false);
            g_open = false;
            g_sector = -1;
            write_state(0, -1);
        }
    } // namespace

    void tick(float delta_seconds)
    {
        if (g_written.open < 0) write_state(0, -1); // старт мода: файл-контракт в закрытом виде
        UObject* pc = g_pc.get();
        ensure_axis_hooks(pc);
        bool focused = game_focused();
        bool down = key_down();
        bool held = focused && down; // в фоне клавиша считается отпущенной
        g_hold_sec = held ? g_hold_sec + delta_seconds : 0;
        float dx = g_raw[0], dy = g_raw[1]; // сумма осей за кадр с прошлого тика
        g_raw[0] = g_raw[1] = 0;
        UObject* character = Cached::character();

        // Стрелки листают страницы по фронту нажатия; опрос только при фокусе окна игры, действие — только при открытом колесе
        int page_step = 0; // -1 влево, +1 вправо
        if (focused)
        {
            bool left = arrow_down(VK_LEFT), right = arrow_down(VK_RIGHT);
            if (g_open && left && !g_left_prev) page_step = -1;
            else if (g_open && right && !g_right_prev) page_step = 1;
            g_left_prev = left;
            g_right_prev = right;
        }

        if (g_open)
        {
            if (!held || !(Net::connected() || Presence::debug_active()) || !on_foot(character))
            {
                close_wheel(focused && !down); // отпустили клавишу в окне игры — жест уходит; связь, машина, фокус — без жеста
                return;
            }
            if (page_step && GestureDefs::PageCount > 1)
            {
                g_page = (g_page + page_step + GestureDefs::PageCount) % GestureDefs::PageCount;
                g_sector = -1;
                g_ax = g_ay = 0;
                write_state(1, -1);
            }
            g_ax += kSignX * dx;
            g_ay += kSignY * dy;
            float len = std::hypot(g_ax, g_ay);
            if (len > MaxLen)
            {
                g_ax *= MaxLen / len;
                g_ay *= MaxLen / len;
            }
            int sector = selectable(sector_of(g_ax, g_ay));
            if (sector != g_sector)
            {
                g_sector = sector;
                write_state(1, sector);
            }
        }
        else if (held && g_hold_sec >= HoldSec && (Net::connected() || Presence::debug_active()) && on_foot(character) && set_look(pc, true))
        {
            g_open = true;
            g_page = std::min(g_page, GestureDefs::PageCount - 1); // страница прошлого открытия, но не дальше таблицы
            g_ax = g_ay = 0;
            g_sector = -1;
            write_state(1, -1);
        }
    }

    void on_map_loaded()
    {
        if (g_open) set_look(g_pc.get(), false); // старый контроллер ушёл: новый начинает с открытой камерой
        g_open = false;
        g_sector = -1;
        g_hold_sec = 0;
        g_raw[0] = g_raw[1] = 0;
        g_ax = g_ay = 0;
        g_written = View{-1, -1, -2}; // заново записать
        write_state(0, -1);
    }

    void set_key(const std::string& name)
    {
        int vk = vk_of(name);
        if (!vk)
        {
            if (name != g_warned_key) // одно предупреждение на каждое новое неверное имя
            {
                g_warned_key = name;
                Output::send<LogLevel::Warning>(STR("[Gesture] неверная клавиша жеста в coop.ini (gesture_key): нужна A–Z, 0–9 или F1–F12 — остаётся J\n"));
            }
            vk = VkJ;
        }
        g_vk = vk;
    }

    void debug_wheel(int what) { write_file(View{what == -2 ? 0 : 1, g_page, what >= 0 ? what : -1}); }

    void debug_page(int page)
    {
        g_page = page;
        g_sector = -1;
        write_state(g_open ? 1 : 0, -1);
    }
} // namespace GestureWheel
