#include "WorldSync.h"

#include <DynamicOutput/DynamicOutput.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/UClass.hpp>
#include <Unreal/UObjectGlobals.hpp>

#include "Game/Cached.h"
#include "Game/UFunctionCall.h"
#include "Networking/Net.h"
#include "Sync/AnchorSync.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iterator>
#include <map>
#include <unordered_map>
#include <vector>

using namespace RC;
using namespace RC::Unreal;

// Реестр объектов зоны, пилот В5 (docs/sync/WORLD_REGISTRY.md): у обоих ПК свои объекты из таблицы классов
// регистрируются при появлении (BeginPlay, Р1а) с ключом «индекс класса + позиция при регистрации, см»; своё изменение состояния уходит WorldState,
// присланное применяется к объекту с ближайшим ключом. Изменения игроков шлют оба напрямую (последнее побеждает);
// исходное состояние при регистрации объявляет только Host (§3.4) — иначе разные случайные двери поменялись бы местами
namespace WorldSync
{
    namespace
    {
        // Реестр — по хукам BeginPlay/EndPlay (Р1а); опрос только читает состояния зарегистрированных (без FindAllOf) — дешёвый, 4 раза в секунду
        constexpr uint64_t PollMs = 250, SettleMs = 8000, WantedTimeoutMs = 10'000, DigestMs = 5000, HelloAfterMs = 3000;

        struct Vec // FVector UE 4.27 — float
        {
            float X, Y, Z;
        };

        struct ClassInfo
        {
            const TCHAR* Name;
            uint8_t (*Read)(UObject*);
            void (*Apply)(UObject*, uint8_t);
        };

        // Генератор: 1 — сломан. Сломать — как сейв (Broken + BeginPlay_FromLoad); вышку Tesla гасит опрос AnchorSync
        uint8_t generator_read(UObject* g) { return AnchorSync::generator_broken(g) ? 1 : 0; }
        void generator_apply(UObject* g, uint8_t state)
        {
            if (state == 1 && !AnchorSync::generator_broken(g)) AnchorSync::break_generator(g);
        }

        // Дверь зоны (FindAllOf берёт и наследника BP_Door_Double_C), EN_BuildingDoorState: 0 закрыта, 1/2 открыта в одну/другую сторону,
        // 3 заперта. Состояние в пакете: биты 0–1 — основная створка (CurrentState), 2–3 — вторая у двойной (OtherDoorCurrentState).
        // Применить — как ход игрока (recon/reference/zone.md «Двери зданий»): цель анимации + таймлайн створки; «Set Door from State»
        // для 0 вторую створку не закрывает
        struct Rot // FRotator UE 4.27
        {
            float Pitch, Yaw, Roll;
        };
        struct Leaf
        {
            const TCHAR *State, *Timeline, *Start, *Target, *Closed, *Pos, *Neg, *Rate;
            const TCHAR* From; // откуда угол начала: переменная BP; nullptr — Yaw меша SM_DoorMesh (так делает BP основной створки)
            float NegSign;     // цель для 2: основная −MaxDoorAngleYNeg, вторая +MaxDoorAngleYNegOther
        };
        constexpr Leaf MainLeaf{STR("CurrentState"), STR("AnimTimeline"), STR("AnimStart"), STR("AnimTarget"), STR("AnimTargetClosed"),
                                STR("MaxDoorAngleYPos"), STR("MaxDoorAngleYNeg"), STR("PlayRateMult"), nullptr, -1.f};
        constexpr Leaf OtherLeaf{STR("OtherDoorCurrentState"), STR("Timeline_0"), STR("AnimStartOther"), STR("AnimTargetOther"), STR("AnimTargetClosedOther"),
                                 STR("MaxDoorAngleYPosOther"), STR("MaxDoorAngleYNegOther"), STR("PlayRateMultOther"), STR("currentRotOtherDoor"), 1.f};

        bool is_double(UObject* d)
        {
            auto* other = property<UObject*>(d, STR("OtherDoor")); // компонент есть только у BP_Door_Double_C
            return other && *other;
        }
        uint8_t leaf_read(UObject* d, const Leaf& l)
        {
            auto* s = property<uint8_t>(d, l.State);
            return s ? *s & 3 : 0;
        }
        uint8_t door_read(UObject* d) { return static_cast<uint8_t>(leaf_read(d, MainLeaf) | (is_double(d) ? leaf_read(d, OtherLeaf) << 2 : 0)); }

        // shortcut: замки не ставим и не снимаем (3 пропускаем), подсказку «Открыть/Закрыть» (FText) и звук не трогаем — добавить, если заметно в игре
        void leaf_animate(UObject* d, const Leaf& l, uint8_t state)
        {
            auto* cur = property<uint8_t>(d, l.State);
            auto* timeline = property<UObject*>(d, l.Timeline);
            auto *start = property<float>(d, l.Start), *target = property<float>(d, l.Target), *closed = property<float>(d, l.Closed);
            auto *pos = property<float>(d, l.Pos), *neg = property<float>(d, l.Neg), *rate = property<float>(d, l.Rate);
            auto* closing = property<bool>(d, STR("IsClosing"));
            if (!cur || !timeline || !*timeline || !start || !target || !closed || !pos || !neg || !rate || !closing) return;
            if (state > 2 || *cur == 3 || *cur == state) return;
            float from = NAN;
            if (l.From)
            {
                if (auto* f = property<float>(d, l.From)) from = *f;
            }
            else if (auto* mesh = property<UObject*>(d, STR("SM_DoorMesh")); mesh && *mesh)
            {
                if (auto* r = property<Rot>(*mesh, STR("RelativeRotation"))) from = r->Yaw;
            }
            if (std::isnan(from)) return;
            float to = state == 0 ? *closed : state == 1 ? *pos : *neg * l.NegSign;
            *start = from, *target = to, *cur = state, *closing = state == 0;
            float span = std::fabs(to - from);
            if (span < 0.5f) return; // уже на месте: таймлайн не нужен (и делить на 0 нельзя)
            UFunctionCall set_rate(*timeline, STR("SetPlayRate"));
            if (auto* p = set_rate ? set_rate.param<float>(STR("NewRate")) : nullptr) *p = 50.f / span * *rate, set_rate.call();
            if (UFunctionCall play(*timeline, STR("PlayFromStart")); play) play.call();
        }
        void door_apply(UObject* d, uint8_t state)
        {
            leaf_animate(d, MainLeaf, state & 3);
            if (is_double(d)) leaf_animate(d, OtherLeaf, (state >> 2) & 3);
        }

        // Раздвижная дверь (BP_Door_Sliding_Single_C: двери трейлеров и т. п.; отдельная ветка, не наследник BP_Door_Single_C).
        // CurrentState: 0 закрыта, 2 открыта, 3 заперта. Меш SM_DoorMesh едет по X от AnimTargetClosed к MaxOffsetOpen таймлайном AnimTimeline;
        // применить — как BP при взаимодействии (проверено мостом 2026-11-25: Closet открылась в −100 и закрылась). Замки не трогаем
        uint8_t sliding_read(UObject* d)
        {
            auto* s = property<uint8_t>(d, STR("CurrentState"));
            return s ? *s & 3 : 0;
        }
        void sliding_apply(UObject* d, uint8_t state)
        {
            auto* cur = property<uint8_t>(d, STR("CurrentState"));
            auto* timeline = property<UObject*>(d, STR("AnimTimeline"));
            auto *start = property<float>(d, STR("AnimStart")), *target = property<float>(d, STR("AnimTarget"));
            auto *closed = property<float>(d, STR("AnimTargetClosed")), *open = property<float>(d, STR("MaxOffsetOpen"));
            auto* mesh = property<UObject*>(d, STR("SM_DoorMesh"));
            if (!cur || !timeline || !*timeline || !start || !target || !closed || !open || !mesh || !*mesh) return;
            if ((state != 0 && state != 2) || *cur == 3 || *cur == state) return;
            auto* rel = property<Rot>(*mesh, STR("RelativeLocation")); // FVector, но X — первое поле, как у Rot.Pitch
            if (!rel) return;
            float from = rel->Pitch, to = state == 0 ? *closed : *open;
            *start = from, *target = to, *cur = state;
            float span = std::fabs(to - from);
            if (span < 0.5f) return;
            UFunctionCall set_rate(*timeline, STR("SetPlayRate"));
            if (auto* p = set_rate ? set_rate.param<float>(STR("NewRate")) : nullptr) *p = 100.f / span, set_rate.call();
            if (UFunctionCall play(*timeline, STR("PlayFromStart")); play) play.call();
        }

        // Шкаф ресурсов (BP_Base_StorageCabinet_C и наследники; recon/reference/loot.md «D2»): 1 — открыт. Открыть — как вскрытие замка
        // в BP (OnLockOpened): убрать меш замка, затем родной OnOpen (ставит Opened, дверцы таймлайном, подсветка предметов). Закрыть игра не умеет
        uint8_t cabinet_read(UObject* c)
        {
            auto* opened = property<bool>(c, STR("Opened"));
            return opened && *opened ? 1 : 0;
        }
        void cabinet_apply(UObject* c, uint8_t state)
        {
            if (state != 1 || cabinet_read(c)) return;
            if (auto* lock = property<UObject*>(c, STR("SM_CylinderStorageCabinet_Door_Lock")); lock && *lock)
            {
                UFunctionCall destroy(*lock, STR("K2_DestroyComponent"));
                if (auto* p = destroy ? destroy.param<UObject*>(STR("Object")) : nullptr) *p = c, destroy.call();
            }
            if (UFunctionCall open(c, STR("OnOpen")); open) open.call();
        }

        // Индекс строки уходит в пакет: только дописывать в конец, иначе поднимать Coop::ProtocolVersion
        constexpr ClassInfo Classes[] = {
                {STR("BP_Spawn_Resource_Plasma_PlasmaGenerator_C"), generator_read, generator_apply},
                {STR("BP_Door_Single_C"), door_read, door_apply},
                {STR("BP_Base_StorageCabinet_C"), cabinet_read, cabinet_apply},
                {STR("BP_Door_Sliding_Single_C"), sliding_read, sliding_apply},
        };

        constexpr uint8_t WatchOnly = 0xFF; // Entry.Class для списка наблюдения: только наличие, без состояния и пакетов WorldState

        struct Entry
        {
            uint8_t Class;      // строка таблицы или WatchOnly
            int32_t X, Y, Z;    // ключ: позиция при регистрации
            uint8_t Known;      // состояние, которое собеседник уже знает (своё отправленное или его присланное)
            uint64_t Born;      // когда зарегистрирован: первые SettleMs игра ещё доводит объект (сейв, случайные двери)
            uint32_t ClassHash; // FNV-1a имени класса — для сводки сверки (одинаков у обоих ПК)
            bool Rekeyed = false; // позиция-ключ уже обновлена после доводки (SettleMs)
        };

        struct Wanted
        {
            Coop::WorldStateBody Body;
            uint64_t Since;
        };

        struct ClassHit
        {
            FName Name{}; // имя класса сверяем: сборщик мусора мог выгрузить класс, а на его адрес встать другой
            int Index = -1; // строка таблицы, WatchOnly или −1 — не наблюдаем
            uint32_t Hash = 0;
        };

        bool g_enabled = false, g_host = false;
        uint64_t g_poll_ms = 0, g_digest_ms = 0, g_digest_logged_ms = 0;
        size_t g_logged_count = 0;
        uint64_t g_loaded_ms = 0; // Client: когда загрузилась карта (0 — ещё нет)
        bool g_hello_sent = false;
        uint64_t g_logged_ms = 0;
        Hook::GlobalCallbackId g_begin{}, g_end{};
        std::map<UObject*, Entry> g_registry; // живые: вносит хук BeginPlay, убирает EndPlay (уничтожение, выгрузка уровня и карты)
        std::vector<Wanted> g_wanted;         // присланное раньше, чем объект появился у нас
        std::unordered_map<UClass*, ClassHit> g_class_index;

        using RC::Unreal::Cached::now_ms;

        Vec location(UObject* actor)
        {
            Vec at{NAN, NAN, NAN};
            UFunctionCall fn(actor, STR("K2_GetActorLocation"));
            if (auto* ret = fn ? fn.param<Vec>(STR("ReturnValue")) : nullptr) fn.call(), at = *ret;
            return at;
        }

        int64_t dist2(const Entry& e, int32_t x, int32_t y, int32_t z)
        {
            int64_t dx = e.X - x, dy = e.Y - y, dz = e.Z - z;
            return dx * dx + dy * dy + dz * dz;
        }

        uint32_t fnv1a(const void* data, size_t size, uint32_t h = 2166136261u)
        {
            for (size_t i = 0; i < size; ++i) h = (h ^ static_cast<const uint8_t*>(data)[i]) * 16777619u;
            return h;
        }

        // Список наблюдения (Р1б, только наличие): аномалии, якоря, портал выхода — классы из срезов зоны 2026-11-21.
        // Пиявки — нет: их ведёт LeechSync, у Client свои заменены марионетками — различались бы всегда
        bool watched(const StringType& name)
        {
            if (name.find(STR("Leech")) != StringType::npos) return false;
            return name.starts_with(STR("BP_Hazard")) || name.starts_with(STR("BP_Spawn_Anchor_")) || name.find(STR("ExitPortal")) != StringType::npos;
        }

        // Строка таблицы для класса актёра (с наследниками, как FindAllOf: BP_Door_Double_C → BP_Door_Single_C), WatchOnly или −1.
        // Цепочку предков обходим один раз на класс — BeginPlay при загрузке карты зовётся тысячи раз
        const ClassHit& class_index(UClass* cls)
        {
            auto& hit = g_class_index[cls];
            FName name = cls->GetNamePrivate();
            if (!hit.Name.Equals(name))
            {
                auto text = cls->GetName();
                hit = {name, -1, fnv1a(text.data(), text.size() * sizeof(text[0]))};
                for (UStruct* s = cls; s && hit.Index < 0; s = s->GetSuperStruct())
                    for (int c = 0; c < static_cast<int>(std::size(Classes)); ++c)
                        if (s->GetName() == Classes[c].Name) hit.Index = c;
                if (hit.Index < 0 && watched(text)) hit.Index = WatchOnly;
            }
            return hit;
        }

        // Р1а: регистрация в момент появления — и для объектов из сейва (их BeginPlay идёт внутри LoadMap), и для подгружаемых уровней
        void on_begin(AActor* actor)
        {
            if (!g_enabled || !actor) return;
            const ClassHit& hit = class_index(actor->GetClassPrivate());
            if (hit.Index < 0) return;
            // у каждой двери гаража есть копия в /Engine/Transient у (0,0,0) со своим состоянием — не в мире (проверено мостом 2026-11-21)
            if (actor->GetFullName().find(STR("/Engine/Transient")) != std::wstring::npos) return;
            Vec p = location(actor);
            if (std::isnan(p.X)) return;
            g_registry[actor] = {static_cast<uint8_t>(hit.Index), static_cast<int32_t>(std::lround(p.X)), static_cast<int32_t>(std::lround(p.Y)),
                                 static_cast<int32_t>(std::lround(p.Z)), 0, now_ms(), hit.Hash};
        }

        void on_end(AActor* actor) { g_registry.erase(actor); }

        // Р1б: объект в сводке — хеш класса, позиция при регистрации с округлением, состояние (у наблюдаемых 0)
        struct DigestItem
        {
            int32_t X, Y, Z;
            uint32_t ClassHash;
            uint8_t State;
        };

        int32_t cell_of(int32_t cm) { return static_cast<int32_t>(std::floor(cm / static_cast<double>(Coop::ReconcileCellCm))); }
        int32_t rounded(int32_t cm) { return static_cast<int32_t>(std::lround(cm / static_cast<double>(Coop::ReconcileRoundCm))); }

        using CellMap = std::map<std::pair<int32_t, int32_t>, std::vector<std::array<uint32_t, 5>>>;

        // Раскладывает объекты по уже заданным клеткам и считает суммы: общая часть Host (клетки вокруг себя) и Client (клетки из пакета Host)
        std::vector<Coop::ReconcileCellSum> hash_cells(CellMap& cells, const std::vector<DigestItem>& items)
        {
            for (const DigestItem& it : items)
                if (auto c = cells.find({cell_of(it.X), cell_of(it.Y)}); c != cells.end())
                    c->second.push_back({it.ClassHash, static_cast<uint32_t>(rounded(it.X)), static_cast<uint32_t>(rounded(it.Y)), static_cast<uint32_t>(rounded(it.Z)), it.State});
            std::vector<Coop::ReconcileCellSum> out;
            for (auto& [key, objects] : cells)
            {
                std::sort(objects.begin(), objects.end());
                out.push_back({static_cast<int16_t>(key.first), static_cast<int16_t>(key.second), fnv1a(objects.data(), objects.size() * sizeof(objects[0]))});
            }
            return out;
        }

        // Клетки мировой сетки с центром в R от (hx, hy) — и пустые тоже: Client по ним увидит «есть только у меня». Сумма не зависит
        // от порядка объектов (сортировка); общая для Host и Client (Р1в считает теми же hash_cells)
        std::vector<Coop::ReconcileCellSum> cell_sums(int32_t hx, int32_t hy, const std::vector<DigestItem>& items)
        {
            constexpr int32_t C = Coop::ReconcileCellCm, R = Coop::ReconcileRadiusCm;
            CellMap cells;
            for (int32_t cx = cell_of(hx) - R / C - 1; cx <= cell_of(hx) + R / C + 1; ++cx)
                for (int32_t cy = cell_of(hy) - R / C - 1; cy <= cell_of(hy) + R / C + 1; ++cy)
                {
                    double dx = cx * double{C} + C / 2.0 - hx, dy = cy * double{C} + C / 2.0 - hy;
                    if (dx * dx + dy * dy <= double{R} * R) cells[{cx, cy}];
                }
            return hash_cells(cells, items);
        }

        // Самопроверка при старте (без игры): порядок объектов не меняет сумму, состояние меняет, клеток в шаре ~80
        bool cell_sums_selftest()
        {
            DigestItem a{120, 80, 5, 7, 1}, b{-4999, 30, 0, 9, 0};
            auto s1 = cell_sums(0, 0, {a, b}), s2 = cell_sums(0, 0, {b, a});
            a.State = 0;
            auto s3 = cell_sums(0, 0, {a, b});
            auto same = [](const auto& x, const auto& y) { return x.size() == y.size() && std::memcmp(x.data(), y.data(), x.size() * sizeof(x[0])) == 0; };
            return s1.size() >= 70 && s1.size() <= 90 && same(s1, s2) && !same(s1, s3);
        }

        // Ближайший того же класса в допуске; неоднозначно — два на равном ненулевом расстоянии (совпавшие точно взаимозаменяемы, В4)
        std::map<UObject*, Entry>::iterator find(const Coop::WorldStateBody& b, bool& ambiguous)
        {
            ambiguous = false;
            auto best = g_registry.end();
            int64_t best_d = INT64_MAX;
            for (auto it = g_registry.begin(); it != g_registry.end(); ++it)
            {
                if (it->second.Class != b.Class) continue;
                int64_t d = dist2(it->second, b.X, b.Y, b.Z);
                if (d > int64_t{Coop::WorldMatchCm} * Coop::WorldMatchCm) continue;
                if (d < best_d) best = it, best_d = d, ambiguous = false;
                else if (d == best_d && d > 0) ambiguous = true;
            }
            return best;
        }

        // true — пакет обработан (применён, уже так или отброшен); false — объекта ещё нет, ждать
        bool try_apply(const Coop::WorldStateBody& b)
        {
            bool ambiguous = false;
            auto it = find(b, ambiguous);
            const ClassInfo& info = Classes[b.Class];
            if (ambiguous)
            {
                Output::send<LogLevel::Warning>(STR("[WorldSync] {} у ({}, {}, {}): два кандидата на равном расстоянии — не применяю\n"), info.Name, b.X, b.Y, b.Z);
                return true;
            }
            if (it == g_registry.end()) return false;
            UObject* actor = it->first;
            bool already = info.Read(actor) == b.State;
            if (!already) info.Apply(actor, b.State);
            uint8_t now_state = info.Read(actor);
            it->second.Known = now_state; // не отсылать обратно — ни принятое, ни своё, если игра не приняла (иначе пинг-понг)
            Output::send<LogLevel::Verbose>(STR("[WorldSync] получено: {} у ({}, {}, {}) состояние {} — {}\n"), info.Name, b.X, b.Y, b.Z, b.State,
                                            already ? STR("уже так") : now_state == b.State ? STR("применено") : STR("игра не приняла"));
            return true;
        }

        // Р1б: Host раз в DigestMs шлёт суммы клеток вокруг себя (без связи — только считает, для лога). Строка лога раз в минуту
        void send_digest(uint64_t now, bool connected)
        {
            g_digest_ms = now;
            UObject* me = Cached::character();
            Vec at = me ? location(me) : Vec{NAN, NAN, NAN};
            if (std::isnan(at.X)) return;
            std::vector<DigestItem> items;
            items.reserve(g_registry.size());
            for (auto& [actor, e] : g_registry)
                items.push_back({e.X, e.Y, e.Z, e.ClassHash, e.Class == WatchOnly ? uint8_t{0} : Classes[e.Class].Read(actor)});
            auto sums = cell_sums(static_cast<int32_t>(std::lround(at.X)), static_cast<int32_t>(std::lround(at.Y)), items);
            uint16_t count = static_cast<uint16_t>(sums.size());
            std::vector<uint8_t> payload(sizeof(count) + sums.size() * sizeof(sums[0]));
            std::memcpy(payload.data(), &count, sizeof(count));
            std::memcpy(payload.data() + sizeof(count), sums.data(), sums.size() * sizeof(sums[0]));
            if (connected) Net::send(Coop::ReconcileDigest, payload);
            if (now - g_digest_logged_ms < 60'000) return;
            g_digest_logged_ms = now;
            size_t inside = 0; // объектов в клетках сводки
            for (const DigestItem& it : items)
            {
                double dx = (cell_of(it.X) + 0.5) * Coop::ReconcileCellCm - at.X, dy = (cell_of(it.Y) + 0.5) * Coop::ReconcileCellCm - at.Y;
                if (dx * dx + dy * dy <= double{Coop::ReconcileRadiusCm} * Coop::ReconcileRadiusCm) ++inside;
            }
            Output::send<LogLevel::Verbose>(STR("[Reconcile] сводка: клеток {}, объектов в них {} из {}, {} байт — {}\n"), sums.size(), inside, items.size(), payload.size(),
                                            connected ? STR("отправлено") : STR("нет связи, не отправлено"));
        }
        // Р1в, Client: суммы тех же клеток по своему реестру. Клетка пишется в лог, когда не совпала в двух сводках подряд (10 с) —
        // иначе шум от доводки и догрузки; первые 15 с после загрузки карты не сравниваем. Итог — раз в минуту
        void on_digest(const uint8_t* body, size_t size)
        {
            constexpr uint64_t QuietMs = 15'000, SummaryMs = 60'000;
            static std::map<std::pair<int32_t, int32_t>, int> streak; // клетка → сколько сводок подряд не совпала
            static uint64_t summary_ms = 0;
            if (!g_enabled || g_host || size < sizeof(uint16_t)) return;
            uint16_t count = 0;
            std::memcpy(&count, body, sizeof(count));
            if (size != sizeof(count) + count * sizeof(Coop::ReconcileCellSum)) return;
            uint64_t now = now_ms();
            if (!g_loaded_ms || now - g_loaded_ms < QuietMs) return;
            std::vector<Coop::ReconcileCellSum> theirs(count);
            std::memcpy(theirs.data(), body + sizeof(count), count * sizeof(Coop::ReconcileCellSum));
            CellMap cells;
            for (auto& c : theirs) cells[{c.X, c.Y}];
            std::vector<DigestItem> items;
            items.reserve(g_registry.size());
            for (auto& [actor, e] : g_registry)
                items.push_back({e.X, e.Y, e.Z, e.ClassHash, e.Class == WatchOnly ? uint8_t{0} : Classes[e.Class].Read(actor)});
            auto mine = hash_cells(cells, items);
            std::map<std::pair<int32_t, int32_t>, uint32_t> mine_by_cell;
            for (auto& c : mine) mine_by_cell[{c.X, c.Y}] = c.Hash;
            size_t bad = 0;
            for (auto& c : theirs)
            {
                std::pair<int32_t, int32_t> key{c.X, c.Y};
                if (mine_by_cell[key] == c.Hash)
                {
                    streak.erase(key);
                    continue;
                }
                ++bad;
                if (++streak[key] == 2)
                {
                    size_t here = 0; // объектов реестра в этой клетке у Client
                    for (auto& it : items) here += cell_of(it.X) == c.X && cell_of(it.Y) == c.Y;
                    Output::send<LogLevel::Verbose>(STR("[Reconcile] клетка ({}, {}) не совпала 2 сводки подряд: у меня объектов {}\n"), c.X, c.Y, here);
                }
            }
            if (now - summary_ms >= SummaryMs)
            {
                summary_ms = now;
                Output::send<LogLevel::Verbose>(STR("[Reconcile] сверка с Host: клеток {}, не совпало {}\n"), theirs.size(), bad);
            }
        }
    } // namespace

    void install(bool enabled)
    {
        g_enabled = enabled;
        if (enabled)
        {
            Net::on(Coop::WorldState, on_state);
            Net::on(Coop::WorldHello, on_hello);
            Net::on(Coop::ReconcileDigest, on_digest); // Host свой пакет не получает; разбор — только у Client (Р1в)
            if (!cell_sums_selftest()) Output::send<LogLevel::Error>(STR("[Reconcile] самопроверка сводки НЕ прошла — суммы клеток неверны\n"));
            g_begin = Hook::RegisterBeginPlayPostCallback([](Hook::TCallbackIterationData<void>&, AActor* actor) { on_begin(actor); },
                                                          {false, false, STR("PacificDriveCoop"), STR("WorldSyncBegin")});
            g_end = Hook::RegisterEndPlayPostCallback([](Hook::TCallbackIterationData<void>&, AActor* actor, auto) { on_end(actor); },
                                                      {false, false, STR("PacificDriveCoop"), STR("WorldSyncEnd")});
        }
        Output::send<LogLevel::Verbose>(STR("[WorldSync] реестр зоны {} (coop.ini world_sync){}\n"),
                                        enabled ? STR("включён: генераторы и двери через WorldState") : STR("выключен: генераторы по-старому"),
                                        !enabled ? STR("") : g_begin && g_end ? STR(", хуки BeginPlay/EndPlay есть") : STR(", хуков BeginPlay/EndPlay НЕТ — реестр пуст"));
    }

    void uninstall()
    {
        if (g_begin) Hook::UnregisterCallback(g_begin);
        if (g_end) Hook::UnregisterCallback(g_end);
    }

    bool enabled() { return g_enabled; }

    // LoadMap Pre: старый мир ещё цел, BeginPlay новых актёров будет после — чистить здесь, а не в Post (там реестр уже наполнен)
    void on_map_loading()
    {
        g_registry.clear();
        g_wanted.clear();
        g_class_index.clear(); // классы старой карты выгрузятся
    }

    void on_map_loaded()
    {
        g_loaded_ms = now_ms();
        g_hello_sent = false;
    }

    // Host: у Client карта загружена — его прежние пакеты WorldState могли прийти до этого и пропасть. Забываем, что он «уже знает»;
    // ближайший tick пошлёт все состояния, отличные от 0 (0 у Client и так исходное)
    void on_hello(const uint8_t*, size_t)
    {
        if (!g_enabled) return;
        for (auto& [actor, e] : g_registry) e.Known = 0;
        Output::send<LogLevel::Verbose>(STR("[WorldSync] Client загрузил карту — досылаю состояние зоны ({} объектов в реестре)\n"), g_registry.size());
    }

    void on_state(const uint8_t* body, size_t size)
    {
        Coop::WorldStateBody b{};
        if (!g_enabled || size < sizeof(b)) return;
        std::memcpy(&b, body, sizeof(b));
        if (b.Class >= std::size(Classes))
        {
            Output::send<LogLevel::Warning>(STR("[WorldSync] неизвестный класс {} — у собеседника другая таблица?\n"), b.Class);
            return;
        }
        if (!try_apply(b)) g_wanted.push_back({b, now_ms()});
    }

    void tick(bool is_host)
    {
        if (!g_enabled) return;
        g_host = is_host;
        uint64_t now = now_ms();
        if (now - g_poll_ms < PollMs) return;
        g_poll_ms = now;
        if (g_registry.size() != g_logged_count && now - g_logged_ms >= 5000)
        {
            size_t per_class[std::size(Classes) + 1]{}; // последний — список наблюдения
            for (auto& [actor, e] : g_registry) ++per_class[e.Class == WatchOnly ? std::size(Classes) : e.Class];
            Output::send<LogLevel::Verbose>(STR("[WorldSync] реестр: {} (генераторов {}, дверей {}, раздвижных {}, наблюдаемых {})\n"), g_registry.size(), per_class[0], per_class[1], per_class[3],
                                            per_class[std::size(Classes)]);
            g_logged_count = g_registry.size(), g_logged_ms = now;
        }
        bool connected = Net::connected();
        if (!connected) g_hello_sent = false; // после обрыва спросим снова
        if (!is_host && connected && g_loaded_ms && !g_hello_sent && now - g_loaded_ms >= HelloAfterMs)
        {
            g_hello_sent = true;
            Net::send(Coop::WorldHello, {});
            Output::send<LogLevel::Verbose>(STR("[WorldSync] карта готова — прошу у Host состояние зоны\n"));
        }
        for (size_t i = 0; connected && i < g_wanted.size();)
        {
            const auto& w = g_wanted[i];
            bool done = try_apply(w.Body);
            if (!done && now - w.Since < WantedTimeoutMs)
            {
                ++i;
                continue;
            }
            if (!done)
                Output::send<LogLevel::Warning>(STR("[WorldSync] {} у ({}, {}, {}) за {} с не появился — состояние {} не применено\n"), Classes[w.Body.Class].Name, w.Body.X,
                                                w.Body.Y, w.Body.Z, WantedTimeoutMs / 1000, w.Body.State);
            g_wanted.erase(g_wanted.begin() + static_cast<std::ptrdiff_t>(i));
        }
        for (auto& [actor, e] : g_registry)
        {
            if (e.Class == WatchOnly) continue;
            uint8_t state = Classes[e.Class].Read(actor);
            // Исходное объявляет только Host (§3.4): у Client «известным» считается своё — пока объект доводится и пока нет связи.
            // Host держит 0 — после подключения и доводки объявит всё, что не 0
            if (!connected || now - e.Born < SettleMs)
            {
                if (!is_host) e.Known = state;
                else if (!connected) e.Known = 0; // при доводке Host своё Known не трогает: там может быть принятое от Client
                continue;
            }
            if (!e.Rekeyed)
            {
                // Ключ — позиция после доводки, а не при BeginPlay: в новой зоне игра двигает генератор уже после появления (Host: позиция при
                // BeginPlay, Client: из сейва — уже конечная; лог 2026-11-22 20:16, сдвиг ≈ 6 м). Сохранённые из сейва объекты не сдвигаются
                e.Rekeyed = true;
                Vec p = location(actor);
                if (!std::isnan(p.X))
                {
                    int32_t x = static_cast<int32_t>(std::lround(p.X)), y = static_cast<int32_t>(std::lround(p.Y)), z = static_cast<int32_t>(std::lround(p.Z));
                    if (x != e.X || y != e.Y || z != e.Z)
                        Output::send<LogLevel::Verbose>(STR("[WorldSync] {}: ключ ({}, {}, {}) → ({}, {}, {}) после доводки\n"), Classes[e.Class].Name, e.X, e.Y, e.Z, x, y, z);
                    e.X = x, e.Y = y, e.Z = z;
                }
            }
            if (state == e.Known) continue;
            e.Known = state; // и 0 тоже: дверь закрыли — состояние обратимо
            Coop::WorldStateBody b{e.Class, e.X, e.Y, e.Z, state};
            std::vector<uint8_t> payload(sizeof(b));
            std::memcpy(payload.data(), &b, sizeof(b));
            Net::send(Coop::WorldState, payload);
            Output::send<LogLevel::Verbose>(STR("[WorldSync] отправлено: {} у ({}, {}, {}) состояние {}\n"), Classes[e.Class].Name, e.X, e.Y, e.Z, state);
        }
        if (is_host && now - g_digest_ms >= DigestMs) send_digest(now, connected);
    }
} // namespace WorldSync
