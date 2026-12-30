// Module 1: dumpling (friend-dumpling) element-injection chain probe.
// Uses the proven BuffTools injection path (AliveElementSystem.InjectElement)
// to place the game's LockHpElement on a wild boss, then samples a timeline so
// we can see whether the lock holds, expires, or is overridden.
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
using Clock = std::chrono::steady_clock;

constexpr const char* kManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
constexpr const char* kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
constexpr const char* kEntity = "Lens.Gameplay.Modules.BigWorld.Entity";
constexpr const char* kData = "Lens.Gameplay.Modules.BigWorld.BaseData";
constexpr const char* kAliveProperty = "Lens.Gameplay.Modules.BigWorld.AliveProperty";
constexpr const char* kElementProperty = "Lens.Gameplay.Modules.BigWorld.ElementProperty";
constexpr const char* kBaseElement = "Lens.Gameplay.Modules.BigWorld.BaseElement";
constexpr const char* kElements = "Lens.Gameplay.Modules.BigWorld.AliveElementSystem";
constexpr const char* kAdd = "Lens.Gameplay.Modules.BigWorld.AddElementStruct";
constexpr const char* kVerify = "CustomBattleVerifyInfo";
constexpr const char* kLockHpElement = "Lens.Gameplay.Modules.BigWorld.LockHpElement";
constexpr const char* kEntityType = "Lens.Gameplay.Modules.BigWorld.EEntityType";
constexpr const char* kMonsterType = "Lens.Gameplay.Modules.BigWorld.EMonsterType";
constexpr const char* kMonsters =
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr const char* kInt = "System.Int32";
// COMMON_LOCK_HP_ELEMENT_CONFIG_ID, observed as mov ecx,0x2A09C6B2 in LockHp.
constexpr std::int32_t kLockConfig = 0x2A09C6B2;

struct State {
    cabbird::plugins::native::Cache cache;
    std::int32_t boss_enum{}, monster_boss{}, alive{};
    std::int32_t entity{};
    std::uint64_t unique{};
    Object* handle{};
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

CabbirdStatusV1 Status(std::uint32_t code) { return {code, 0, {}}; }
CabbirdStatusV1 Success() { return Status(CABBIRD_STATUS_V1_OK); }
void Log(const std::string& t) {
    if (g_core && g_core->log) g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(t));
}
Class* ClassOf(Runtime& r, Object* o) { return r.Api().v1.il2cpp_object_get_class(o); }
Object* Property(Runtime& r, Object* o, const char* n, const char* t) {
    const std::string g = std::string("get_") + n;
    return r.Invoke(r.Method(ClassOf(r, o), g.c_str(), t), o);
}
template <class T> T Get(Runtime& r, Object* o, const char* n, const char* t) {
    return r.Value<T>(Property(r, o, n, t), t);
}
Object* DataOf(Runtime& r, Object* h) {
    if (!h) return nullptr;
    if (!r.Value<bool>(r.Invoke(r.Method(ClassOf(r, h), "IsValid", "System.Boolean"), h))) return nullptr;
    auto* e = r.Invoke(r.Method(ClassOf(r, h), "get_entity", kEntity), h);
    if (!e) return nullptr;
    auto* d = r.Ref(e, "data", "@ref");
    Require(!d || r.Is(d, r.Class(kData)), "data type mismatch");
    return d;
}

std::string Sample(Runtime& r, State& s) {
    auto id = s.entity;
    auto* h = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true), nullptr, {&id});
    auto* d = DataOf(r, h);
    if (!d) return "entity gone";
    auto* p = Property(r, d, "aliveProperty", kAliveProperty);
    if (!p) return "no aliveProperty";
    std::int32_t rows = -1;
    try {
        auto* dic = r.Ref(p, "m_lockHpDataDic", "@ref");
        if (dic) rows = r.Value<std::int32_t>(r.Invoke(r.Method(ClassOf(r, dic), "get_Count", kInt), dic));
    } catch (...) {}
    bool elem = false;
    if (s.unique) {
        try {
            auto* ep = Property(r, d, "elementProperty", kElementProperty);
            auto key = s.unique;
            elem = r.Invoke(r.Method(ClassOf(r, ep), "GetExistByUniqueId", kBaseElement,
                {"System.UInt64"}), ep, {&key}) != nullptr;
        } catch (...) {}
    }
    char buf[512]{};
    std::snprintf(buf, sizeof(buf),
        "id=%d hp=%.0f/%.0f tot=%.0f/%.0f idx=%d/%d lock=%d/%d/%d rows=%d elem=%d alive=%d dead=%d",
        id, Get<float>(r, p, "hp", "System.Single"), Get<float>(r, p, "maxHp", "System.Single"),
        Get<float>(r, p, "TotalHp", "System.Single"), Get<float>(r, p, "totalMaxHp", "System.Single"),
        (int)Get<std::int32_t>(r, p, "hpIndex", kInt), (int)Get<std::int32_t>(r, p, "hpCount", kInt),
        (int)Get<std::int32_t>(r, p, "lockHpPercent", kInt),
        (int)Get<std::int32_t>(r, p, "lockHpFullPercent", kInt),
        (int)Get<std::int32_t>(r, p, "lockTotalHpPercent", kInt),
        (int)rows, elem ? 1 : 0,
        (int)Get<std::int32_t>(r, d, "aliveState", "Lens.Gameplay.Modules.BigWorld.EEntityAliveState"),
        r.Value<bool>(r.Invoke(r.Method(kManager, "IsEntityDead", "System.Boolean", {kInt}, true),
            nullptr, {&id})) ? 1 : 0);
    return buf;
}

CabbirdStatusV1 CABBIRD_CALL Pass(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& s = *static_cast<State*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &s.cache);
        if (!s.alive) {
            s.boss_enum = r.Enum(kEntityType, "KiBoBoss");
            s.monster_boss = r.Enum(kMonsterType, "BOSS");
            s.alive = r.Enum("Lens.Gameplay.Modules.BigWorld.EEntityAliveState", "Alive");
        }
        if (s.entity <= 0) {
            auto* list = r.Invoke(r.Method(kManager, "GetAllMonsters", kMonsters, {}, true));
            for (auto* h : r.Items(list)) {
                try {
                    auto* d = DataOf(r, h);
                    if (!d) continue;
                    std::int32_t mt = -1;
                    try { mt = Get<std::int32_t>(r, d, "monsterType", kMonsterType); } catch (...) {}
                    const auto et = Get<std::int32_t>(r, d, "entityType", kEntityType);
                    if (mt == s.monster_boss || et == s.boss_enum) {
                        s.entity = Get<std::int32_t>(r, d, "entityId", kInt);
                        s.handle = h;
                        break;
                    }
                } catch (...) {}
            }
        }
        std::string rep = s.entity > 0 ? Sample(r, s) : "no boss found";
        { std::scoped_lock g(s.mutex); s.report = rep; }
        if (s.entity > 0) Log("[DUMPLING] " + rep);
        return Success();
    } catch (const std::exception& e) {
        Log(std::string("[DUMPLING] pass failed: ") + e.what());
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Act(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& s = *static_cast<State*>(raw);
    const int a = g_action.exchange(0);
    if (!a) return Success();
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &s.cache);
        if (s.entity <= 0) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        auto id = s.entity;
        std::string log = "act=" + std::to_string(a) + " id=" + std::to_string(id);
        if (a == 1) {
            // Proven BuffTools injection: DEFAULT + s_null, sizes read at runtime.
            auto* addCls = r.Class(kAdd);
            auto* verCls = r.Class(kVerify);
            std::uint32_t align{};
            const auto addSize = r.Api().il2cpp_class_value_size(addCls, &align);
            const auto verSize = r.Api().il2cpp_class_value_size(verCls, &align);
            std::vector<std::uint8_t> add(addSize), ver(verSize);
            auto* defF = r.Field(kAdd, "DEFAULT", kAdd, true);
            auto* nullF = r.Field(kVerify, "s_null", kVerify, true);
            r.Api().v1.il2cpp_field_static_get_value(defF, add.data());
            r.Api().v1.il2cpp_field_static_get_value(nullF, ver.data());
            std::int32_t zero{}; std::uint64_t zero64{};
            auto cfg = kLockConfig;
            void* args[]{&cfg, &zero, &id, &id, add.data(), ver.data(), nullptr, &zero,
                nullptr, &zero, &zero64, &zero};
            r.Invoke(r.Method(kElements, "InjectElement", "System.Void",
                {kInt, kInt, kInt, kInt, kAdd, kVerify,
                 "System.Collections.Generic.List<Protocal.Cs.AttributeEntry>", kInt,
                 "System.Collections.Generic.List<Protocal.Cs.BattleLinkNode>", kInt,
                 "System.UInt64", kInt}, true), nullptr, args);
            std::uint64_t unique{}; bool present{};
            void* has[]{s.handle, &cfg, &unique};
            r.Invoke(r.Method(kElements, "HasElement", "System.Boolean",
                {kHandle, kInt, "System.UInt64&"}, true), nullptr, has);
            s.unique = unique;
            log += " inject present=" + std::to_string(present ? 1 : 0) +
                   " unique=" + std::to_string(unique);
            if (unique) {
                auto* d = DataOf(r, s.handle);
                auto* ep = Property(r, d, "elementProperty", kElementProperty);
                auto* el = r.Invoke(r.Method(ClassOf(r, ep), "GetExistByUniqueId", kBaseElement,
                    {"System.UInt64"}), ep, {&unique});
                if (el) {
                    std::int32_t low = 500, high = 10000; bool total = false;
                    r.Invoke(r.Method(ClassOf(r, el), "SetLockPercent", "System.Void",
                        {kInt, kInt, "System.Boolean"}), el, {&low, &high, &total});
                    r.Invoke(r.Method(ClassOf(r, el), "Execute", "System.Void"), el);
                    log += " set+execute ok";
                } else log += " element not found";
            }
        } else if (a == 2) {
            std::int32_t low = 500, high = 10000; bool total = false;
            auto* b = r.Invoke(r.Method(kLockHpElement, "LockHp", "System.UInt64",
                {kInt, kInt, kInt, "System.Boolean"}, true), nullptr, {&id, &low, &high, &total});
            s.unique = r.Value<std::uint64_t>(b);
            log += " LockHp unique=" + std::to_string(s.unique);
        } else if (a == 3 && s.unique) {
            auto cfg = kLockConfig;
            r.Invoke(r.Method(kElements, "FreeElement", "System.Void",
                {"System.UInt64", kInt}, true), nullptr, {&s.unique, &cfg});
            log += " freed";
            s.unique = 0;
        }
        log += " | " + Sample(r, s);
        Log("[DUMPLING] " + log);
        std::scoped_lock g(s.mutex);
        s.report = log;
        return Success();
    } catch (const std::exception& e) {
        Log(std::string("[DUMPLING] act failed: ") + e.what());
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** ctx) {
    if (!host || !ctx) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *ctx = nullptr;
    try {
        const Host sv(host);
        g_core = sv.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        g_ui = sv.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        const auto il = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        g_il2cpp = il && il->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? il.get() : nullptr;
        if (!g_ui || !g_ui->begin_window || !g_ui->text || !g_ui->button ||
            !g_il2cpp || !g_il2cpp->with_runtime_v2) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        g_state.cache = {}; g_state.entity = 0; g_state.unique = 0; g_state.handle = nullptr;
        g_state.report.clear(); g_state.next = {};
        *ctx = &g_state;
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void*) { g_running.store(true); return Success(); }
CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) { g_running.store(false); return Success(); }
void CABBIRD_CALL Unload(void*) { g_core = nullptr; g_ui = nullptr; g_il2cpp = nullptr; }

void CABBIRD_CALL Update(void*, double) {
    try {
        if (!g_running.load()) return;
        if (g_action.load() != 0)
            static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, Act, &g_state));
        const auto now = Clock::now();
        if (now < g_state.next) return;
        g_state.next = now + std::chrono::milliseconds(500);
        static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, Pass, &g_state));
    } catch (...) {}
}

void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1* ui) {
    try {
        if (!ui || !g_running.load()) return;
        int open = 1;
        if (!ui->begin_window(ui->user, StringView("Dumpling Chain###dumpling-chain"), &open, 0)) {
            ui->end_window(ui->user); return;
        }
        std::string rep;
        { std::scoped_lock g(g_state.mutex); rep = g_state.report; }
        ui->text(ui->user, StringView(rep.empty() ? "scanning..." : rep));
        if (ui->button(ui->user, StringView("Inject lock element (food chain)"), 0, 0)) g_action.store(1);
        if (ui->button(ui->user, StringView("LockHp static (compare)"), 0, 0)) g_action.store(2);
        if (ui->button(ui->user, StringView("Free element"), 0, 0)) g_action.store(3);
        ui->end_window(ui->user);
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d)) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("yandifei.dumpling-chain"), StringView("Dumpling Chain"), StringView("yandifei"),
        StringView("0.0.1"), Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
