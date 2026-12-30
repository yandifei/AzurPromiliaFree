// LockHpElement diagnosis probe -- reports, step by step, why the element lock
// does not hold on a boss. Read-only except for the button that calls the same
// entry points the real plugin uses.
#include "cabbird/plugin_support/native_runtime.hpp"

#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/ui.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace {
using namespace cabbird::sdk;
using cabbird::plugins::native::Require;
using Object = CabbirdIl2CppObjectV1;
using Class = CabbirdIl2CppClassV1;
using Runtime = cabbird::plugins::native::Runtime;

constexpr const char* kManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
constexpr const char* kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
constexpr const char* kEntity = "Lens.Gameplay.Modules.BigWorld.Entity";
constexpr const char* kData = "Lens.Gameplay.Modules.BigWorld.BaseData";
constexpr const char* kAliveProperty = "Lens.Gameplay.Modules.BigWorld.AliveProperty";
constexpr const char* kElementProperty = "Lens.Gameplay.Modules.BigWorld.ElementProperty";
constexpr const char* kBaseElement = "Lens.Gameplay.Modules.BigWorld.BaseElement";
constexpr const char* kLockHpElement = "Lens.Gameplay.Modules.BigWorld.LockHpElement";
constexpr const char* kEntityType = "Lens.Gameplay.Modules.BigWorld.EEntityType";
constexpr const char* kMonsters =
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr const char* kAliveList =
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr const char* kBoss = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
constexpr const char* kInt = "System.Int32";
constexpr const char* kMonsterType = "Lens.Gameplay.Modules.BigWorld.EMonsterType";
using Clock = std::chrono::steady_clock;

struct State {
    cabbird::plugins::native::Cache cache;
    std::int32_t boss{}, alive{};
    std::int32_t entity{};
    std::mutex mutex;
    std::string report;
    Clock::time_point next{};
};

const CabbirdCoreServiceV1* g_core{};
const CabbirdUiServiceV1* g_ui{};
const CabbirdIl2CppServiceV2* g_il2cpp{};
State g_state;
std::atomic_bool g_running{};
std::atomic<int> g_action{};
std::atomic_bool g_tick_logged{};
std::atomic_bool g_pass_logged{};
std::atomic_bool g_scan_logged{};
std::atomic_bool g_kinds_logged{};

CabbirdStatusV1 Status(std::uint32_t code) { return {code, 0, {}}; }
CabbirdStatusV1 Success() { return Status(CABBIRD_STATUS_V1_OK); }
void Log(const std::string& text) {
    if (g_core && g_core->log) g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(text));
}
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

std::string Diagnose(Runtime& r, State& state) {
    std::string out;
    auto id = state.entity;
    auto* handle = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true), nullptr, {&id});
    auto* data = DataOf(r, handle);
    if (!data) return "no entity data for id=" + std::to_string(id);
    auto* property = Property(r, data, "aliveProperty", kAliveProperty);
    if (!property) return "no aliveProperty";
    char buf[512]{};
    std::snprintf(buf, sizeof(buf), "entity=%d hpCount=%d hpIndex=%d hp=%.1f maxHp=%.1f lockHp=%d lockFull=%d lockTotal=%d",
        id,
        static_cast<int>(Get<std::int32_t>(r, property, "hpCount", kInt)),
        static_cast<int>(Get<std::int32_t>(r, property, "hpIndex", kInt)),
        Get<float>(r, property, "hp", "System.Single"),
        Get<float>(r, property, "maxHp", "System.Single"),
        static_cast<int>(Get<std::int32_t>(r, property, "lockHpPercent", kInt)),
        static_cast<int>(Get<std::int32_t>(r, property, "lockHpFullPercent", kInt)),
        static_cast<int>(Get<std::int32_t>(r, property, "lockTotalHpPercent", kInt)));
    out = buf;
    try {
        auto* elements = Property(r, data, "elementProperty", kElementProperty);
        if (elements) {
            auto* list = r.Invoke(r.Method(ClassOf(r, elements), "get_existElements", "@ref"), elements);
            const auto items = r.Items(list);
            out += " existElements=" + std::to_string(static_cast<int>(items.size()));
            for (std::size_t i = 0; i < items.size() && i < 12; ++i) {
                try {
                    auto* element = items[i];
                    const auto name = r.View().TypeName(
                        r.Api().v1.il2cpp_class_get_type(ClassOf(r, element)));
                    std::int32_t config_id{};
                    try { config_id = r.Read<std::int32_t>(element, "elementConfigId", kInt); } catch (...) {}
                    out += " [" + std::string(name) + " cfg=" + std::to_string(config_id) + "]";
                } catch (...) {}
            }
        } else out += " noElementProperty";
    } catch (const std::exception& e) { out += std::string(" elementsError=") + e.what(); }
    return out;
}

CabbirdStatusV1 CABBIRD_CALL DiagnosePass(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& state = *static_cast<State*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &state.cache);
        if (!g_pass_logged.exchange(true)) Log("[LOCKHP-DIAG] diagnose pass entered");
        if (!state.alive) {
            Log("[LOCKHP-DIAG] resolving enums");
            state.boss = r.Enum(kEntityType, "KiBoBoss");
            Log("[LOCKHP-DIAG] boss enum=" + std::to_string(state.boss));
            state.alive = r.Enum("Lens.Gameplay.Modules.BigWorld.EEntityAliveState", "Alive");
            Log("[LOCKHP-DIAG] alive enum=" + std::to_string(state.alive));
        }
        auto boss_type = state.boss;
        auto* list = r.Invoke(r.Method(kManager, "GetKiBoList", kMonsters, {kEntityType}, true), nullptr,
            {&boss_type});
        Log("[LOCKHP-DIAG] GetKiBoList(KiBoBoss) returned");
        std::string report;
        const auto boss_items = r.Items(list);
        Log("[LOCKHP-DIAG] boss list count=" + std::to_string(boss_items.size()));
        auto* all = r.Invoke(r.Method(kManager, "GetAllMonsters", kMonsters, {}, true));
        std::string kinds;
        std::int32_t boss_type_value{};
        try { boss_type_value = r.Enum(kMonsterType, "BOSS"); } catch (...) {}
        for (auto* handle : r.Items(all)) {
            try {
                auto* d = DataOf(r, handle);
                if (!d) continue;
                const auto mt = Get<std::int32_t>(r, d, "monsterType", kMonsterType);
                if (mt == boss_type_value) {
                    state.entity = Get<std::int32_t>(r, d, "entityId", kInt);
                    kinds += " BOSS(id=" + std::to_string(state.entity) + ")";
                }
            } catch (...) {}
        }
        Log("[LOCKHP-DIAG] monsterType scan:" + (kinds.empty() ? " none" : kinds));
        for (auto* handle : boss_items) {
            try {
                auto* data = DataOf(r, handle);
                if (!data) continue;
                state.entity = Get<std::int32_t>(r, data, "entityId", kInt);
                report = Diagnose(r, state);
                break;
            } catch (const std::exception& e) {
                Log(std::string("[LOCKHP-DIAG] boss item error: ") + e.what());
            } catch (...) {}
        }
        std::scoped_lock guard(state.mutex);
        state.report = report.empty()
            ? "GetKiBoList(KiBoBoss) returned no live boss"
            : report;
        return Success();
    } catch (const std::exception& e) {
        Log(std::string("[LOCKHP-DIAG] pass failed: ") + e.what());
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        Log("[LOCKHP-DIAG] pass failed: unknown exception");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL RunAction(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& state = *static_cast<State*>(raw);
    const int action = g_action.exchange(0);
    if (!action) return Success();
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &state.cache);
        if (state.entity <= 0) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        std::string log = "action=" + std::to_string(action) + " entity=" + std::to_string(state.entity);
        if (action == 1) {
            auto id = state.entity;
            std::int32_t low = 500, high = 10000;
            bool total = true;
            auto* boxed = r.Invoke(r.Method(kLockHpElement, "LockHp", "System.UInt64",
                {kInt, kInt, kInt, "System.Boolean"}, true), nullptr, {&id, &low, &high, &total});
            const auto unique = r.Value<std::uint64_t>(boxed);
            log += " LockHp unique=" + std::to_string(unique);
            if (unique) {
                auto* handle = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true), nullptr, {&id});
                auto* data = DataOf(r, handle);
                if (data) {
                    try {
                        auto* elements = Property(r, data, "elementProperty", kElementProperty);
                        auto unique_key = unique;
                        auto* element = r.Invoke(r.Method(ClassOf(r, elements), "GetExistByUniqueId", kBaseElement,
                            {"System.UInt64"}, false), elements, {&unique_key});
                        log += element ? " elementFound=yes" : " elementFound=no";
                    } catch (const std::exception& e) { log += std::string(" findError=") + e.what(); }
                }
                log += " | " + Diagnose(r, state);
            }
        }
        Log("[LOCKHP-DIAG] " + log);
        std::scoped_lock guard(state.mutex);
        state.report = log;
        return Success();
    } catch (const std::exception& e) {
        Log(std::string("[LOCKHP-DIAG] action failed: ") + e.what());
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
            !g_ui->text || !g_ui->button ||
            !g_il2cpp || g_il2cpp->struct_size < sizeof(*g_il2cpp) || !g_il2cpp->with_runtime_v2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        g_state.cache = {};
        g_state.boss = 0;
        g_state.alive = 0;
        g_state.entity = 0;
        g_state.report.clear();
        g_state.next = {};
        g_tick_logged.store(false);
        g_pass_logged.store(false);
        g_kinds_logged.store(false);
        *context = &g_state;
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void*) { g_running.store(true); return Success(); }
CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) { g_running.store(false); return Success(); }
void CABBIRD_CALL Unload(void*) {
    g_core = nullptr; g_ui = nullptr; g_il2cpp = nullptr;
    g_state.cache = {};
    g_state.boss = 0; g_state.alive = 0; g_state.entity = 0;
    g_state.report.clear(); g_state.next = {};
    g_tick_logged.store(false);
    g_pass_logged.store(false);
    g_scan_logged.store(false);
    g_kinds_logged.store(false);
}

void CABBIRD_CALL Update(void*, double) {
    try {
        if (!g_running.load()) return;
        if (!g_tick_logged.exchange(true)) Log("[LOCKHP-DIAG] first update tick");
        if (g_action.load() != 0)
            static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, RunAction, &g_state));
        const auto now = Clock::now();
        if (now < g_state.next) return;
        g_state.next = now + std::chrono::milliseconds(1000);
        static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, DiagnosePass, &g_state));
    } catch (...) {}
}

void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1* ui) {
    try {
        if (!ui || !g_running.load()) return;
        const auto title = StringView("LockHp Diag###lockhp-diag");
        int open = 1;
        if (!ui->begin_window(ui->user, title, &open, 0)) { ui->end_window(ui->user); return; }
        std::string report;
        { std::scoped_lock guard(g_state.mutex); report = g_state.report; }
        ui->text(ui->user, StringView(report.empty() ? "scanning for boss..." : report));
        if (ui->button(ui->user, StringView("Call LockHp(500,10000,total=true)"), 0, 0)) g_action.store(1);
        ui->end_window(ui->user);
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("yandifei.lockhp-diag"), StringView("LockHp Diag"), StringView("yandifei"),
        StringView("0.0.1"), Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
