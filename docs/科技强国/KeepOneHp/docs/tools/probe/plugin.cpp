// Keep One HP Probe -- read-only diagnostic for monster HP lock state.
//
// Bosses in this game use multiple HP phases whose HP is applied from the
// server (Protocal.Cs.ObjBattlePhaseInfo -> ApplyServerPhaseHp -> AliveProperty.SetHp).
// SetHp does not consult m_lockHpDataDic, so the stock KeepOneHp lock can be
// overwritten. This plugin only reads state and, when the operator presses a
// button, tries the game's own LockHpElement (the mechanism the "friend dumpling"
// food uses) so both channels can be compared in one run.

#include "cabbird/plugin_support/native_runtime.hpp"

#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/ui.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace {
using namespace cabbird::sdk;
using cabbird::plugins::native::Require;
using Object = CabbirdIl2CppObjectV1;
using Class = CabbirdIl2CppClassV1;
using Runtime = cabbird::plugins::native::Runtime;
using Clock = std::chrono::steady_clock;

constexpr const char* kManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
constexpr const char* kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
constexpr const char* kEntity = "Lens.Gameplay.Modules.BigWorld.Entity";
constexpr const char* kData = "Lens.Gameplay.Modules.BigWorld.BaseData";
constexpr const char* kAliveProperty = "Lens.Gameplay.Modules.BigWorld.AliveProperty";
constexpr const char* kEntityType = "Lens.Gameplay.Modules.BigWorld.EEntityType";
constexpr const char* kCampType = "Lens.Gameplay.Modules.BigWorld.ECampType";
constexpr const char* kAliveState = "Lens.Gameplay.Modules.BigWorld.EEntityAliveState";
constexpr const char* kLockHpElement = "Lens.Gameplay.Modules.BigWorld.LockHpElement";
constexpr const char* kMonsters =
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr const char* kInt = "System.Int32";

constexpr const char* kProbePath =
    "B:\\AzurPromiliaFree\\docs\\科技强国\\.temp\\keep-one-hp-probe.csv";
constexpr auto kSampleInterval = std::chrono::milliseconds(400);

struct Vec3 { float x{}, y{}, z{}; };
struct State {
    cabbird::plugins::native::Cache cache;
    bool enums{};
    std::int32_t boss{}, alive{}, monster{}, camp{};
    std::int32_t entity{};
    std::int32_t version{};
    bool capture{true};
    int last_action{};
    std::string last;
    std::string action_result;
    Clock::time_point next{};
};

const CabbirdCoreServiceV1* g_core{};
const CabbirdUiServiceV1* g_ui{};
const CabbirdIl2CppServiceV2* g_il2cpp{};
State g_state;
std::atomic_bool g_running{};
std::atomic<int> g_action{};
std::mutex g_text_mutex;
bool g_header_written{};

CabbirdStatusV1 Status(std::uint32_t code) { return {code, 0, {}}; }
CabbirdStatusV1 Success() { return Status(CABBIRD_STATUS_V1_OK); }

Class* ClassOf(Runtime& r, Object* object) { return r.Api().v1.il2cpp_object_get_class(object); }

Object* Property(Runtime& r, Object* object, const char* name, const char* type) {
    const std::string getter = std::string("get_") + name;
    return r.Invoke(r.Method(ClassOf(r, object), getter.c_str(), type), object);
}
template <class T>
T Get(Runtime& r, Object* object, const char* name, const char* type) {
    return r.Value<T>(Property(r, object, name, type), type);
}

Object* DataOf(Runtime& r, Object* handle) {
    if (!handle) return nullptr;
    if (!r.Value<bool>(r.Invoke(r.Method(ClassOf(r, handle), "IsValid", "System.Boolean"), handle)))
        return nullptr;
    auto* entity = r.Invoke(r.Method(ClassOf(r, handle), "get_entity", kEntity), handle);
    if (!entity) return nullptr;
    auto* data = r.Ref(entity, "data", "@ref");
    Require(!data || r.Is(data, r.Class(kData)), "entity data reference type mismatch");
    return data;
}

Vec3 Position(Runtime& r, Object* data) {
    auto* box = r.Invoke(r.Method(ClassOf(r, data), "GetPosition", "UnityEngine.Vector3"), data);
    return {r.Read<float>(box, "x", "System.Single"), r.Read<float>(box, "y", "System.Single"),
        r.Read<float>(box, "z", "System.Single")};
}

float Distance(const Vec3& a, const Vec3& b) {
    const double dx = double(a.x) - b.x, dy = double(a.y) - b.y, dz = double(a.z) - b.z;
    return static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
}

bool Dead(Runtime& r, std::int32_t entity) {
    auto value = entity;
    return r.Value<bool>(r.Invoke(
        r.Method(kManager, "IsEntityDead", "System.Boolean", {kInt}, true), nullptr, {&value}));
}

void Log(const std::string& text) {
    if (!g_core || !g_core->log) return;
    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(text));
}

// Reads one boss row; every field is optional and a failure drops the row, not
// the sample.
std::string Sample(Runtime& r, State& state, Object* data, float distance, std::string& error) {
    const auto id = Get<std::int32_t>(r, data, "entityId", kInt);
    const auto version = Get<std::int32_t>(r, data, "version", kInt);
    auto* property = Property(r, data, "aliveProperty", kAliveProperty);
    if (!property) { error = "no aliveProperty"; return {}; }
    const auto hp_count = Get<std::int32_t>(r, property, "hpCount", kInt);
    const auto hp_index = Get<std::int32_t>(r, property, "hpIndex", kInt);
    const auto hp = Get<float>(r, property, "hp", "System.Single");
    const auto max_hp = Get<float>(r, property, "maxHp", "System.Single");
    const auto total_hp = Get<float>(r, property, "TotalHp", "System.Single");
    const auto total_max_hp = Get<float>(r, property, "totalMaxHp", "System.Single");
    const auto lock_hp = Get<std::int32_t>(r, property, "lockHpPercent", kInt);
    const auto lock_full = Get<std::int32_t>(r, property, "lockHpFullPercent", kInt);
    const auto lock_total = Get<std::int32_t>(r, property, "lockTotalHpPercent", kInt);
    std::int32_t lock_rows{-1};
    try {
        auto* dict = r.Ref(property, "m_lockHpDataDic", "@ref");
        if (dict)
            lock_rows = r.Value<std::int32_t>(
                r.Invoke(r.Method(ClassOf(r, dict), "get_Count", kInt), dict));
    } catch (...) { lock_rows = -2; }
    const auto alive = Get<std::int32_t>(r, data, "aliveState", kAliveState);
    const auto dead = Dead(r, id);
    state.entity = id;
    state.version = version;
    char line[512]{};
    std::snprintf(line, sizeof(line),
        "%lld,%d,%d,%.2f,%d,%d,%.1f,%.1f,%.1f,%.1f,%d,%d,%d,%d,%d,%d,%d",
        static_cast<long long>(Clock::now().time_since_epoch().count() / 1000000), id, version,
        distance, static_cast<int>(hp_count), static_cast<int>(hp_index), hp, max_hp, total_hp,
        total_max_hp, lock_hp, lock_full, lock_total, lock_rows, alive, dead ? 1 : 0,
        state.last_action);
    return line;
}

CabbirdStatusV1 CABBIRD_CALL ProbePass(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& state = *static_cast<State*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &state.cache);
        if (!state.enums) {
            state.boss = r.Enum(kEntityType, "KiBoBoss");
            state.monster = r.Enum(kEntityType, "Monster");
            state.camp = r.Enum(kCampType, "Monster");
            state.alive = r.Enum(kAliveState, "Alive");
            state.enums = true;
        }
        auto* me = r.Invoke(r.Method(kManager, "get_ControllingHeroEntity", kHandle, {}, true));
        auto* self = DataOf(r, me);
        const Vec3 origin = self ? Position(r, self) : Vec3{};
        std::vector<std::string> rows;
        auto* list = r.Invoke(r.Method(kManager, "GetAllMonsters", kMonsters, {}, true));
        for (auto* handle : r.Items(list)) {
            if (rows.size() >= 4) break;
            try {
                auto* data = DataOf(r, handle);
                if (!data) continue;
                const auto kind = Get<std::int32_t>(r, data, "entityType", kEntityType);
                if (kind != state.boss) continue;
                const auto distance = Distance(origin, Position(r, data));
                if (distance > 150.f) continue;
                std::string error;
                auto row = Sample(r, state, data, distance, error);
                if (!row.empty()) rows.push_back(std::move(row));
            } catch (...) {}
        }
        std::string summary = "no boss in range";
        if (!rows.empty()) summary = rows.front();
        {
            std::scoped_lock guard(g_text_mutex);
            state.last = summary;
        }
        if (state.capture) {
            std::ofstream out(kProbePath, std::ios::app);
            if (out) {
                if (!g_header_written) {
                    out << "ms,entity,version,distance,hpCount,hpIndex,hp,maxHp,totalHp,totalMaxHp,"
                           "lockHp,lockFull,lockTotal,lockRows,alive,dead,action\n";
                    g_header_written = true;
                }
                for (const auto& row : rows) out << row << '\n';
            }
        }
        if (!rows.empty()) {
            for (const auto& row : rows) Log("[K1HP-PROBE] " + row);
        }
        return Success();
    } catch (const std::exception& error) {
        Log(std::string("[K1HP-PROBE] pass failed: ") + error.what());
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

// Deferred action body: runs on Game through with_runtime_v2.
CabbirdStatusV1 CABBIRD_CALL ApplyAction(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& state = *static_cast<State*>(raw);
    const int action = g_action.exchange(0);
    if (!action) return Success();
    state.last_action = action;
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &state.cache);
        auto id = state.entity;
        if (id <= 0) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        if (action == 1 || action == 3) {
            std::int32_t low = action == 1 ? 500 : 100;
            std::int32_t high = 10000;
            bool total = true;
            auto* boxed = r.Invoke(r.Method(kLockHpElement, "LockHp", "System.UInt64",
                {kInt, kInt, kInt, "System.Boolean"}, true), nullptr, {&id, &low, &high, &total});
            const auto unique = r.Value<std::uint64_t>(boxed, "System.UInt64");
            std::scoped_lock guard(g_text_mutex);
            state.action_result = "LockHpElement.LockHp -> uniqueId=" + std::to_string(unique);
            Log("[K1HP-PROBE] " + state.action_result);
        } else if (action == 2) {
            auto* handle = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true), nullptr, {&id});
            auto* data = DataOf(r, handle);
            if (!data) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
            auto* property = Property(r, data, "aliveProperty", kAliveProperty);
            std::int32_t low = 500, high = 10000;
            bool total = true;
            const auto lock_id = r.Value<std::int32_t>(r.Invoke(
                r.Method(ClassOf(r, property), "AddLockHpData", kInt,
                    {kInt, kInt, "System.Boolean"}), property, {&low, &high, &total}));
            std::scoped_lock guard(g_text_mutex);
            state.action_result = "AddLockHpData -> id=" + std::to_string(lock_id);
            Log("[K1HP-PROBE] " + state.action_result);
        }
        return Success();
    } catch (const std::exception& error) {
        std::scoped_lock guard(g_text_mutex);
        state.action_result = std::string("action failed: ") + error.what();
        Log("[K1HP-PROBE] " + state.action_result);
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** context) {
    if (!host || !context) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *context = nullptr;
    try {
        const Host services(host);
        g_core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        g_ui = services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        const auto il2cpp = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        g_il2cpp = il2cpp && il2cpp->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? il2cpp.get() : nullptr;
        if (!g_ui || g_ui->struct_size < sizeof(*g_ui) || !g_ui->begin_window || !g_ui->end_window ||
            !g_ui->text || !g_ui->button || !g_ui->checkbox ||
            !g_il2cpp || g_il2cpp->struct_size < sizeof(*g_il2cpp) || !g_il2cpp->with_runtime_v2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        g_state = {};
        *context = &g_state;
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void*) {
    g_running.store(true);
    g_state.next = {};
    return Success();
}

CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) {
    g_running.store(false);
    return Success();
}

void CABBIRD_CALL Unload(void*) {
    g_core = nullptr;
    g_ui = nullptr;
    g_il2cpp = nullptr;
    g_state = {};
}

void CABBIRD_CALL Update(void*, double) {
    try {
        if (!g_running.load()) return;
        if (g_action.load() != 0)
            static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, ApplyAction, &g_state));
        const auto now = Clock::now();
        if (now < g_state.next) return;
        g_state.next = now + kSampleInterval;
        static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, ProbePass, &g_state));
    } catch (...) {}
}

void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1* ui) {
    try {
        if (!ui || !g_running.load()) return;
        const auto title = StringView("Keep One HP Probe###keep-one-hp-probe");
        int open = 1;
        if (!ui->begin_window(ui->user, title, &open, 0)) { ui->end_window(ui->user); return; }
        std::string last, result;
        int capture = g_state.capture ? 1 : 0;
        {
            std::scoped_lock guard(g_text_mutex);
            last = g_state.last;
            result = g_state.action_result;
        }
        ui->text(ui->user, StringView("Boss row: ms,entity,version,distance,hpCount,hpIndex,hp,maxHp,"
                                      "totalHp,totalMaxHp,lockHp,lockFull,lockTotal,lockRows,alive,dead"));
        ui->text(ui->user, StringView(last));
        if (ui->checkbox(ui->user, StringView("Capture to CSV###k1hp-capture"), &capture))
            g_state.capture = capture != 0;
        ui->text(ui->user, StringView("CSV: B:\\AzurPromiliaFree\\docs\\科技强国\\.temp\\keep-one-hp-probe.csv"));
        if (ui->button(ui->user, StringView("Element lock 5% total (food path)"), 0, 0))
            g_action.store(1);
        if (ui->button(ui->user, StringView("Raw AddLockHpData 5% total"), 0, 0))
            g_action.store(2);
        if (ui->button(ui->user, StringView("Element lock 1% total"), 0, 0))
            g_action.store(3);
        if (!result.empty()) ui->text(ui->user, StringView(result));
        ui->text(ui->user, StringView("Element locks can outlive the plugin; use on a boss you keep alive."));
        ui->end_window(ui->user);
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("yandifei.keep-one-hp-probe"), StringView("Keep One HP Probe"),
        StringView("yandifei"), StringView("0.0.1"), Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
