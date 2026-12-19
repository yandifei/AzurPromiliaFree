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
// The buff the dumpling leaves on wild Kibo, observed in-game as
// "BuffElement type=8 eid=300000 cfg=300000 layer=1 remote=0".
constexpr std::int32_t kDumplingBuff = 300000;

struct State {
    cabbird::plugins::native::Cache cache;
    std::int32_t boss_enum{}, monster_boss{}, alive{};
    std::int32_t entity{};
    std::uint64_t unique{};
    Object* handle{};
    bool list_elements{};
    std::string element_signature;
    Clock::time_point next_activate{};
    std::int32_t normal_entity{};
    std::string normal_signature;
    std::int32_t last_lock{};
    bool replay_lock{};
    std::string last_log;
    double ratio{1.0};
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

std::string SampleEntity(Runtime& r, State& s, std::int32_t entity_id) {
    auto id = entity_id;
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
    if (entity_id == s.entity && s.unique) {
        try {
            auto* ep = Property(r, d, "elementProperty", kElementProperty);
            auto key = s.unique;
            elem = r.Invoke(r.Method(ClassOf(r, ep), "GetExistByUniqueId", kBaseElement,
                {"System.UInt64"}), ep, {&key}) != nullptr;
        } catch (...) {}
    }
    std::int32_t et{-1}, mt{-1}, cfg{-1};
    try { et = Get<std::int32_t>(r, d, "entityType", kEntityType); } catch (...) {}
    try { mt = Get<std::int32_t>(r, d, "monsterType", kMonsterType); } catch (...) {}
    try { cfg = Get<std::int32_t>(r, d, "configId", kInt); } catch (...) {}
    char buf[512]{};
    std::snprintf(buf, sizeof(buf),
        "id=%d et=%d mt=%d cfg=%d hp=%.0f/%.0f tot=%.0f/%.0f idx=%d/%d lock=%d/%d/%d rows=%d elem=%d alive=%d dead=%d",
        id, static_cast<int>(et), static_cast<int>(mt), static_cast<int>(cfg),
        Get<float>(r, p, "hp", "System.Single"), Get<float>(r, p, "maxHp", "System.Single"),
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

std::string Sample(Runtime& r, State& s) { return SampleEntity(r, s, s.entity); }

// Lists every element on the target. The "friend dumpling" effect reaches the
// target as a BuffElement that injects child elements, so a bare LockHpElement
// may not be the shape the server accepts. This dump is how we compare the two.
std::string Elements(Runtime& r, State& s) {
    auto id = s.entity;
    auto* h = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true), nullptr, {&id});
    auto* d = DataOf(r, h);
    if (!d) return "entity gone";
    auto* ep = Property(r, d, "elementProperty", kElementProperty);
    if (!ep) return "no elementProperty";
    auto* list = r.Invoke(r.Method(ClassOf(r, ep), "get_existElements", "@ref"), ep);
    const auto items = r.Items(list);
    std::string out = "elements=" + std::to_string(items.size());
    std::size_t shown{};
    for (auto* el : items) {
        if (shown++ >= 10) break;
        try {
            const auto name = r.View().TypeName(
                r.Api().v1.il2cpp_class_get_type(ClassOf(r, el)));
            std::int32_t cfg = -1, layers = -1, low = -1, high = -1, lockId = -1;
            std::int32_t etype = -1, eid = -1;
            float dur = -1.f;
            bool total = false;
            std::int32_t remote = -1;
            try { cfg = Get<std::int32_t>(r, el, "elementConfigId", kInt); } catch (...) {}
            try { etype = Get<std::int32_t>(r, el, "elementType", "Lens.Gameplay.Modules.BigWorld.EElementType"); } catch (...) {}
            try { eid = Get<std::int32_t>(r, el, "elementId", kInt); } catch (...) {}
            try { layers = Get<std::int32_t>(r, el, "numberLayers", kInt); } catch (...) {}
            try { dur = Get<float>(r, el, "duration", "System.Single"); } catch (...) {}
            // isRemote tells whether the element arrived from the server (true) or was
            // created locally (false); it is the discriminator for "server accepted".
            // The field is a backing field (<isRemote>k__BackingField); read the getter.
            try {
                if (auto* boxed = Property(r, el, "isRemote", "System.Boolean"))
                    remote = r.Value<bool>(boxed) ? 1 : 0;
            } catch (...) {}
            try { low = r.Read<std::int32_t>(el, "m_lowPercent", kInt); } catch (...) {}
            try { high = r.Read<std::int32_t>(el, "m_highPercent", kInt); } catch (...) {}
            try { total = r.Read<bool>(el, "m_lockTotalHp", "System.Boolean"); } catch (...) {}
            try { lockId = r.Read<std::int32_t>(el, "m_lockHpId", kInt); } catch (...) {}
            char line[320]{};
            std::snprintf(line, sizeof(line),
                " | %s type=%d eid=%d cfg=%d layer=%d dur=%.1f remote=%d lock=%d/%d/%d id=%d",
                name.c_str(), etype, eid, cfg, layers, dur, remote, low, high, total ? 1 : 0,
                lockId);
            out += line;
        } catch (...) {}
    }
    return out;
}

// The target already carries a LockHpElement (cfg 705283762) with
// m_lockHpId=0: present but never executed. Activating that instance in place
// is the shape the dumpling relies on; creating a second element is not.
std::string ActivateExisting(Runtime& r, State& s, std::int32_t low, bool total) {
    auto id = s.entity;
    auto* h = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true), nullptr, {&id});
    auto* d = DataOf(r, h);
    if (!d) return "entity gone";
    auto* ep = Property(r, d, "elementProperty", kElementProperty);
    if (!ep) return "no elementProperty";
    auto* list = r.Invoke(r.Method(ClassOf(r, ep), "get_existElements", "@ref"), ep);
    std::string out;
    for (auto* el : r.Items(list)) {
        const auto name = r.View().TypeName(r.Api().v1.il2cpp_class_get_type(ClassOf(r, el)));
        if (name.find("LockHpElement") == std::string::npos) continue;
        std::int32_t before = -1, after = -1, lockIdBefore = -1, lockIdAfter = -1;
        try { before = r.Read<std::int32_t>(el, "m_lowPercent", kInt); } catch (...) {}
        try { lockIdBefore = r.Read<std::int32_t>(el, "m_lockHpId", kInt); } catch (...) {}
        std::int32_t lowV = low, highV = 10000;
        bool totalV = total;
        r.Invoke(r.Method(ClassOf(r, el), "SetLockPercent", "System.Void",
            {kInt, kInt, "System.Boolean"}), el, {&lowV, &highV, &totalV});
        r.Invoke(r.Method(ClassOf(r, el), "Execute", "System.Void"), el);
        try { after = r.Read<std::int32_t>(el, "m_lowPercent", kInt); } catch (...) {}
        try { lockIdAfter = r.Read<std::int32_t>(el, "m_lockHpId", kInt); } catch (...) {}
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
            " activated low %d->%d high=%d total=%d lockId %d->%d",
            before, after, highV, totalV ? 1 : 0, lockIdBefore, lockIdAfter);
        out += buf;
    }
    return out.empty() ? " no LockHpElement on target" : out;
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
            // Challenge bosses (e.g. the lizard duel) are NOT in GetAllMonsters;
            // GlobalExtermination documents this. Try the boss accessor first.
            try {
                auto* bossHandle = r.Invoke(r.Method(kManager, "GetKiBoBoss", kHandle, {}, true));
                auto* bd = DataOf(r, bossHandle);
                if (bd) {
                    const auto bid = Get<std::int32_t>(r, bd, "entityId", kInt);
                    if (bid > 0) {
                        s.entity = bid;
                        s.handle = bossHandle;
                        Log("[DUMPLING] found boss via GetKiBoBoss entity=" + std::to_string(bid));
                    }
                }
            } catch (...) {}
        }
        if (s.entity <= 0) {
            auto* list = r.Invoke(r.Method(kManager, "GetAllMonsters", kMonsters, {}, true));
            // Prefer a live boss; otherwise follow a live ordinary monster so the
            // same probe can measure the small-mob case the dumpling also covers.
            std::int32_t boss_id{};
            Object* boss_handle{};
            std::int32_t normal_id{};
            Object* normal_handle{};
            // Follow the most-damaged target: that is the one the player is hitting,
            // and the only one whose lock behaviour is observable.
            double best_ratio{2.0};
            std::int32_t hurt_id{};
            Object* hurt_handle{};
            for (auto* h : r.Items(list)) {
                try {
                    auto* d = DataOf(r, h);
                    if (!d) continue;
                    std::int32_t mt = -1;
                    try { mt = Get<std::int32_t>(r, d, "monsterType", kMonsterType); } catch (...) {}
                    const auto et = Get<std::int32_t>(r, d, "entityType", kEntityType);
                    const auto candidate = Get<std::int32_t>(r, d, "entityId", kInt);
                    if (candidate <= 0) continue;
                    auto probe = candidate;
                    bool dead = false;
                    try {
                        dead = r.Value<bool>(r.Invoke(r.Method(kManager, "IsEntityDead",
                            "System.Boolean", {kInt}, true), nullptr, {&probe}));
                    } catch (...) {}
                    // Corpses linger in GetAllMonsters; never re-attach to one.
                    if (dead) continue;
                    const auto st = Get<std::int32_t>(r, d, "aliveState",
                        "Lens.Gameplay.Modules.BigWorld.EEntityAliveState");
                    if (st != s.alive) continue;
                    const bool is_boss = mt == s.monster_boss || et == s.boss_enum;
                    if (is_boss) {
                        if (!boss_id) { boss_id = candidate; boss_handle = h; }
                    } else if (!normal_id) {
                        normal_id = candidate;
                        normal_handle = h;
                    }
                    try {
                        auto* pp = Property(r, d, "aliveProperty", kAliveProperty);
                        if (pp) {
                            const auto hp = Get<float>(r, pp, "hp", "System.Single");
                            const auto maxHp = Get<float>(r, pp, "maxHp", "System.Single");
                            if (maxHp > 0.f) {
                                const auto ratio = static_cast<double>(hp) / maxHp;
                                if (ratio < best_ratio) {
                                    best_ratio = ratio;
                                    hurt_id = candidate;
                                    hurt_handle = h;
                                }
                            }
                        }
                    } catch (...) {}
                } catch (...) {}
            }
            s.entity = hurt_id ? hurt_id : (boss_id ? boss_id : normal_id);
            s.handle = hurt_id ? hurt_handle : (boss_id ? boss_handle : normal_handle);
            s.ratio = hurt_id ? best_ratio : 1.0;
        } else {
            // Drop a dead/despawned target so the probe follows the next fight.
            auto dead_id = s.entity;
            bool dead = false;
            try {
                dead = r.Value<bool>(r.Invoke(r.Method(kManager, "IsEntityDead", "System.Boolean",
                    {kInt}, true), nullptr, {&dead_id}));
            } catch (...) {}
            auto* hh = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true),
                nullptr, {&s.entity});
            if (dead || !DataOf(r, hh)) {
                s.entity = 0;
                s.last_lock = 0;
                s.element_signature.clear();
                s.last_log.clear();
            } else {
                // Follow whoever is actually being damaged; staying on an untouched
                // monster made earlier runs measure the wrong entity.
                double current_ratio = 1.0;
                try {
                    auto* dd2 = DataOf(r, hh);
                    auto* pp2 = dd2 ? Property(r, dd2, "aliveProperty", kAliveProperty) : nullptr;
                    if (pp2) {
                        const auto hp2 = Get<float>(r, pp2, "hp", "System.Single");
                        const auto max2 = Get<float>(r, pp2, "maxHp", "System.Single");
                        if (max2 > 0.f) current_ratio = static_cast<double>(hp2) / max2;
                    }
                } catch (...) {}
                if (current_ratio + 0.15 < s.ratio) {
                    s.entity = 0;
                    s.last_lock = 0;
                    s.element_signature.clear();
                    s.last_log.clear();
                } else {
                    s.ratio = current_ratio;
                }
            }
        }
        std::string rep = s.entity > 0 ? Sample(r, s) : "no boss found";
        if (s.entity > 0) {
            // Auto-report every change of the target's element set, so eating the
            // dumpling leaves evidence without any button press.
            const auto now_elements = Elements(r, s);
            if (s.list_elements || now_elements != s.element_signature) {
                s.element_signature = now_elements;
                s.list_elements = false;
                rep += " || " + now_elements;
            }
            // Replay is off by default so a real-dumpling run is not mixed with it.
            // Enable with the "Replay dumpling lock" toggle when comparing.
            const bool replay = s.replay_lock;
            const auto now = Clock::now();
            if (replay && now >= s.next_activate) {
                auto* hh = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true),
                    nullptr, {&s.entity});
                auto* dd = DataOf(r, hh);
                auto* pp = dd ? Property(r, dd, "aliveProperty", kAliveProperty) : nullptr;
                if (pp) {
                    // LockHpElement.Execute removes its previous id first; mirror that
                    // or the lock dictionary grows by one row per tick.
                    if (s.last_lock > 0) {
                        auto previous = s.last_lock;
                        r.Invoke(r.Method(ClassOf(r, pp), "RemoveLockHpData", "System.Void", {kInt}),
                            pp, {&previous});
                    }
                    std::int32_t low = 100, high = 0;
                    bool total = true;
                    const auto lockId = r.Value<std::int32_t>(r.Invoke(
                        r.Method(ClassOf(r, pp), "AddLockHpData", kInt, {kInt, kInt, "System.Boolean"}),
                        pp, {&low, &high, &total}));
                    s.last_lock = lockId;
                    rep += " || dumpling-replay id=" + std::to_string(lockId);
                }
                s.next_activate = now + std::chrono::milliseconds(370);
            }
        }
        // Optional second timeline: a nearby non-boss monster locked with the raw
        // channel, which answers whether the raw lock still bites on ordinary Kibo.
        if (s.normal_entity > 0) {
            const auto line = SampleEntity(r, s, s.normal_entity);
            if (line != s.normal_signature) {
                s.normal_signature = line;
                Log("[DUMPLING-NORMAL] " + line);
                rep += " || NORMAL " + line;
            }
        }
        { std::scoped_lock g(s.mutex); s.report = rep; }
        // 100 ms sampling would flood the log; only publish when something changed.
        if (s.entity > 0 && rep != s.last_log) {
            s.last_log = rep;
            Log("[DUMPLING] " + rep);
        }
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
        } else if (a == 8) {
            // Inject the dumpling's own buff instead of a bare lock: the buff carries
            // the lifetime/condition state the sub-element alone does not.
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
            std::int32_t zero{};
            std::uint64_t zero64{};
            auto cfg = kDumplingBuff;
            void* args[]{&cfg, &zero, &id, &id, add.data(), ver.data(), nullptr, &zero,
                nullptr, &zero, &zero64, &zero};
            r.Invoke(r.Method(kElements, "InjectElement", "System.Void",
                {kInt, kInt, kInt, kInt, kAdd, kVerify,
                 "System.Collections.Generic.List<Protocal.Cs.AttributeEntry>", kInt,
                 "System.Collections.Generic.List<Protocal.Cs.BattleLinkNode>", kInt,
                 "System.UInt64", kInt}, true), nullptr, args);
            std::uint64_t unique{};
            bool present{};
            void* has[]{s.handle, &cfg, &unique};
            r.Invoke(r.Method(kElements, "HasElement", "System.Boolean",
                {kHandle, kInt, "System.UInt64&"}, true), nullptr, has);
            s.unique = unique;
            s.element_signature.clear();
            log += " dumpling-buff present=" + std::to_string(present ? 1 : 0) +
                " unique=" + std::to_string(unique);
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
        } else if (a == 4) {
            s.list_elements = true;
            log += " list elements requested";
        } else if (a == 5) {
            log += ActivateExisting(r, s, 500, false);
        } else if (a == 6) {
            log += ActivateExisting(r, s, 500, true);
        } else if (a == 7) {
            // Lock the nearest non-boss monster with the raw per-bar channel so the
            // ordinary-Kibo behaviour can be measured independently of bosses.
            auto* list = r.Invoke(r.Method(kManager, "GetAllMonsters", kMonsters, {}, true));
            for (auto* hh : r.Items(list)) {
                try {
                    auto* dd = DataOf(r, hh);
                    if (!dd) continue;
                    std::int32_t mt = -1;
                    try { mt = Get<std::int32_t>(r, dd, "monsterType", kMonsterType); } catch (...) {}
                    if (mt == s.monster_boss) continue;
                    const auto nid = Get<std::int32_t>(r, dd, "entityId", kInt);
                    if (nid <= 0 || nid == s.entity) continue;
                    auto* pp = Property(r, dd, "aliveProperty", kAliveProperty);
                    if (!pp) continue;
                    std::int32_t low = 1, high = 10000;
                    bool total = false;
                    const auto lockId = r.Value<std::int32_t>(r.Invoke(
                        r.Method(ClassOf(r, pp), "AddLockHpData", kInt, {kInt, kInt, "System.Boolean"}),
                        pp, {&low, &high, &total}));
                    s.normal_entity = nid;
                    s.normal_signature.clear();
                    log += " normal id=" + std::to_string(nid) + " raw lock=" + std::to_string(lockId);
                    break;
                } catch (...) {}
            }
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
        g_state.next = now + std::chrono::milliseconds(100);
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
        if (ui->button(ui->user, StringView("List elements on target"), 0, 0)) g_action.store(4);
        if (ui->button(ui->user, StringView("Activate existing element 5% per-bar"), 0, 0)) g_action.store(5);
        if (ui->button(ui->user, StringView("Activate existing element 5% total"), 0, 0)) g_action.store(6);
        if (ui->button(ui->user, StringView("Lock nearest normal monster (raw 1/10000)"), 0, 0)) g_action.store(7);
        if (ui->button(ui->user, StringView("Inject dumpling buff 300000"), 0, 0)) g_action.store(8);
        int replay = g_state.replay_lock ? 1 : 0;
        if (ui->checkbox(ui->user, StringView("Replay dumpling lock (100/0/total)"), &replay))
            g_state.replay_lock = replay != 0;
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
