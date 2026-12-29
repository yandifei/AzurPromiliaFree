// Feature base by 1pineappleduck; Sakuya's combat/aura port from
// https://github.com/LA-Sakuya/Cabbird/tree/5b90939/AzurPlugins
#include "runtime.hpp"
#include "cabbird/plugin_support/native_aura.hpp"
#include "ring.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/unity_method_hook.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using namespace combat;
using Clock = std::chrono::steady_clock;
struct Settings {
    int infiniteEnergy{}, stealth{}, captureNoCooldown{}, passiveMonsters{}, infiniteSprint{};
    int ringKill{}, ringGuard{};
    float ringInterval{0.5f};
    std::uint32_t ringHits{24};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, infiniteEnergy, stealth,
    captureNoCooldown, passiveMonsters, infiniteSprint, ringKill, ringGuard, ringInterval, ringHits)
Json Schema() {
    return ObjectSchema({{"infiniteEnergy", ToggleSchema()},
        {"stealth", ToggleSchema()}, {"captureNoCooldown", ToggleSchema()}, {"passiveMonsters", ToggleSchema()},
        {"infiniteSprint", ToggleSchema()}, {"ringKill", ToggleSchema()}, {"ringGuard", ToggleSchema()}, {"ringInterval", NumberSchema(0.2, 2)},
        {"ringHits", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}}}});
}
bool Valid(const Settings& s) {
    return Toggle(s.infiniteEnergy) && Toggle(s.stealth) && Toggle(s.captureNoCooldown) &&
        Toggle(s.passiveMonsters) && Toggle(s.infiniteSprint) && Toggle(s.ringKill) && Toggle(s.ringGuard) &&
        Range(s.ringInterval, 0.2, 2) &&
        s.ringHits >= 1 && s.ringHits <= 64;
}
struct Identity {
    std::int32_t id{}, version{};
    std::uint32_t index{};
    bool operator==(const Identity&) const = default;
};
Identity Identify(Runtime& r, Object* data) {
    return {r.Read<std::int32_t>(data, "<entityId>k__BackingField", "System.Int32"),
        r.Read<std::int32_t>(data, "<version>k__BackingField", "System.Int32"),
        r.Read<std::uint32_t>(data, "<objIndex>k__BackingField", "System.UInt32")};
}
struct Saved {
    Root data{}, control{}, ai{};
    Identity identity;
    bool threat{}, alert{}, attackBlocked{}, skillBlocked{};
};
struct MethodHook {
    CabbirdUnityMethodHookInfoV1 info{sizeof(info)};
    const Method* method{};
};
struct DataRoute { std::uint32_t kind{}, entityOffset{}, dataOffset{}; };
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    FeatureHotkeys hotkeys;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityMethodHookServiceV1* hooks{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::mutex lock;
    Settings settings, effective;
    std::atomic<std::uint32_t> actions{};
    std::atomic_bool running{};
    Cache cache;
    std::map<std::uintptr_t, Saved> passives;
    Root stealthOwner{}, stealthControl{}, sprintOwner{};
    Identity stealthIdentity;
    float petStamina{};
    std::uint32_t monsterCursor{};
    std::uintptr_t pruneCursor{};
    Clock::time_point nextApply{}, nextRing{};
    native_aura::Aura ringDamage;
    Ring ring;
    std::string ringProfileError;
    std::map<std::string, std::string, std::less<>> errors;
    std::array<MethodHook, 3> methodHooks;
    std::atomic_bool sprintEnabled{};
    std::atomic<DWORD> gameThread{};
    Root controlledOwner{};
    std::atomic<std::uintptr_t> controlledData{};
    std::atomic<float> maximumStamina{};
    DataRoute handleRoute;
    std::uint32_t mountPropertyOffset{}, maximumStaminaOffset{}, currentMountStaminaOffset{}, currentPetStaminaOffset{};
};

void SaveSettingsLocked(Context& c) {
    if (!c.config.Queue(Json(c.settings))) c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR,
        StringView(c.text.Text("log.save", "Combat Tools settings could not be saved")));
}
CabbirdStatusV1 BindHotkeys(Context& c, const CabbirdHostApiV1* host) {
    const auto toggle = [&c](const char* id, const char* key, const char* english, int Settings::* member) {
        return FeatureHotkeys::Entry{id,key,english,
            [&c,member]{ std::scoped_lock guard(c.lock); return c.settings.*member != 0; },
            [&c,member](bool value,bool transient){
                std::scoped_lock guard(c.lock);
                c.effective.*member = value ? 1 : 0;
                if (!transient && c.settings.*member != (value ? 1 : 0)) {
                    c.settings.*member = value ? 1 : 0;
                    SaveSettingsLocked(c);
                }
            },{}};
    };
    return c.hotkeys.Bind(host,c.text,{
        toggle("energy","settings.energy","Infinite energy",&Settings::infiniteEnergy),
        toggle("stealth","settings.stealth","Stealth",&Settings::stealth),
        toggle("capture-cd","settings.capture_cd","No capture cooldown",&Settings::captureNoCooldown),
        toggle("passive","settings.passive","Passive monsters",&Settings::passiveMonsters),
        toggle("sprint","settings.sprint","Infinite sprint",&Settings::infiniteSprint),
        toggle("ring-kill","settings.ring_kill","Kibo ring (NPC): knock out the opponents",&Settings::ringKill),
        toggle("ring-guard","settings.ring_guard","Kibo ring (NPC): our fighters take no damage",&Settings::ringGuard),
        {"leave","action.leave","Leave battle",{},{},[&c]{c.actions.fetch_or(1);}}
    });
}
void EditSettings(Context& c, const Settings& previous, const Settings& edited) {
    if (previous == edited || !Valid(edited)) return;
    std::scoped_lock guard(c.lock);
    const auto apply = [&](auto member) {
        if (previous.*member != edited.*member) c.settings.*member = c.effective.*member = edited.*member;
    };
    apply(&Settings::infiniteEnergy); apply(&Settings::stealth);
    apply(&Settings::captureNoCooldown); apply(&Settings::passiveMonsters); apply(&Settings::infiniteSprint);
    apply(&Settings::ringKill); apply(&Settings::ringGuard); apply(&Settings::ringInterval); apply(&Settings::ringHits);
    SaveSettingsLocked(c);
}

#include "hooks.inl"
void Report(Context& c, std::string_view key, std::string_view error) noexcept {
    try {
        auto& previous = c.errors[std::string(key)];
        if (previous == error) return;
        previous.assign(error);
        if (!error.empty()) {
            const std::string_view args[]{key, error};
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                StringView(c.text.Format("log.operation", "Combat Tools: {0}: {1}", args)));
        }
    } catch (...) {}
}
template<class F> bool Run(Context& c, const char* key, F&& fn) {
    try { fn(); Report(c, key, {}); return true; }
    catch (const std::exception& e) { Report(c, key, e.what()); return false; }
    catch (...) { Report(c, key, "Unexpected game operation failure"); return false; }
}
Object* Property(Runtime& r, Object* data, const char* name, const char* type) {
    const std::string getter = std::string("get_") + name;
    return r.Call(r.Function(data, getter.c_str(), {}, type), data);
}
bool Current(Runtime& r, Saved& s) {
    auto* data = r.Held(s.data);
    if (!data || Identify(r, data) != s.identity) return false;
    auto id = s.identity.id;
    auto* handle = r.Call(r.Function(r.FindClass(BigWorld, "EntityManager"), "GetEntity", {"System.Int32"}, HandleType, true), nullptr, {&id});
    return r.Data(handle) == data;
}
void Drop(Runtime& r, Saved& s) { r.Drop(s.data); r.Drop(s.control); r.Drop(s.ai); }
void RestorePassive(Runtime& r, Saved& s) {
    if (Current(r, s)) {
        if (auto* ai = r.Held(s.ai)) {
            r.Call(r.Function(ai, "SetThreatDisabled", {"System.Boolean"}, "System.Void"), ai, {&s.threat});
            r.Call(r.Function(ai, "SetAlertDisabled", {"System.Boolean"}, "System.Void"), ai, {&s.alert});
        }
        if (auto* control = r.Held(s.control)) {
            bool allow = true;
            if (s.attackBlocked) {
                Require(r.Read<Object*>(control, "m_skillSlotFreezeMap", "System.Collections.Generic.Dictionary<System.Int32,System.Int32>") != nullptr,
                    "Monster attack state is not ready for restoration");
                r.Call(r.Function(control, "SetCanAttack", {"System.Boolean"}, "System.Void"), control, {&allow});
                s.attackBlocked = false;
            }
            if (s.skillBlocked) {
                r.Call(r.Function(control, "SetCanSkill", {"System.Boolean"}, "System.Void"), control, {&allow});
                s.skillBlocked = false;
            }
        }
    }
    Drop(r, s);
}
void RestorePassives(Context& c, Runtime& r) {
    for (auto it = c.passives.begin(); it != c.passives.end();) { RestorePassive(r, it->second); it = c.passives.erase(it); }
}
Saved& Remember(Runtime& r, std::map<std::uintptr_t, Saved>& entries, Object* data, Object* control, Object* ai) {
    const auto key = reinterpret_cast<std::uintptr_t>(data);
    auto found = entries.find(key);
    if (found != entries.end() && !Current(r, found->second)) { Drop(r, found->second); entries.erase(found); }
    auto [it, inserted] = entries.try_emplace(key);
    auto& s = it->second;
    if (!inserted) return s;
    try {
        s.identity = Identify(r, data); s.data = r.Keep(data); s.control = r.Keep(control);
        if (ai) {
            s.ai = r.Keep(ai);
            s.threat = r.Read<bool>(ai, "<isThreatDisabled>k__BackingField", "System.Boolean");
            s.alert = r.Read<bool>(ai, "<isAlertDisabled>k__BackingField", "System.Boolean");
        }
        return s;
    } catch (...) { Drop(r, s); entries.erase(it); throw; }
}
void Monster(Context& c, Runtime& r, Object* data, const Settings& settings) {
    auto* control = Property(r, data, "controlProperty", ControlType);
    if (!control) return;
    if (settings.passiveMonsters) {
        auto* ai = Property(r, data, "aiProperty", AiType);
        if (!ai) return;
        auto& saved = Remember(r, c.passives, data, control, ai);
        bool allow = false, disabled = true;
        if (!saved.attackBlocked && r.Read<Object*>(control, "m_skillSlotFreezeMap", "System.Collections.Generic.Dictionary<System.Int32,System.Int32>")) {
            r.Call(r.Function(control, "SetCanAttack", {"System.Boolean"}, "System.Void"), control, {&allow}); saved.attackBlocked = true;
        }
        if (!saved.skillBlocked) { r.Call(r.Function(control, "SetCanSkill", {"System.Boolean"}, "System.Void"), control, {&allow}); saved.skillBlocked = true; }
        r.Call(r.Function(ai, "SetThreatDisabled", {"System.Boolean"}, "System.Void"), ai, {&disabled});
        r.Call(r.Function(ai, "SetAlertDisabled", {"System.Boolean"}, "System.Void"), ai, {&disabled});
        r.Call(r.Function(ai, "SetHasAttackToken", {"System.Boolean"}, "System.Void"), ai, {&allow});
        r.Write(ai, "behaviorTreeTargetEntityId", "System.Int32", 0);
        r.Write<Object*>(ai, "<targetEntity>k__BackingField", HandleType, nullptr);
        r.Write<Object*>(ai, "<moveTargetEntity>k__BackingField", HandleType, nullptr);
    }
}
void Monsters(Context& c, Runtime& r, const Settings& settings) {
    auto* list = r.Call(r.Function(r.FindClass(BigWorld, "EntityManager"), "GetAllMonsters", {}, "", true));
    if (!list) return;
    auto root = r.Keep(list);
    struct Release { Runtime& r; Root& root; ~Release(){ r.Drop(root); } } release{r, root};
    const auto count = r.Value<std::int32_t>(r.Function(list, "get_Count", {}, "System.Int32"), list);
    Require(count >= 0 && count <= 4096, "Monster list exceeds the observed entity budget");
    const auto* item = r.Function(list, "get_Item", {"System.Int32"}, HandleType);
    for (std::int32_t step = 0; step < std::min(count, 64); ++step) {
        std::int32_t index = static_cast<std::int32_t>(c.monsterCursor++ % static_cast<std::uint32_t>(count));
        auto* data = r.Data(r.Call(item, r.Held(root), {&index}));
        if (data) Monster(c, r, data, settings);
    }
    // Keep old generations out of the restore set and bound GC-root retirement work.
    for (auto* entries : {&c.passives}) {
        auto it = entries->upper_bound(c.pruneCursor);
        if (it == entries->end()) it = entries->begin();
        const auto pruneCount = std::min<std::size_t>(entries->size(), 32);
        for (std::size_t i = 0; i < pruneCount && it != entries->end(); ++i) {
            c.pruneCursor = it->first;
            if (!Current(r, it->second)) { Drop(r, it->second); it = entries->erase(it); } else ++it;
        }
    }
}
void RestoreStealth(Context& c, Runtime& r) {
    auto* owner = r.Held(c.stealthOwner);
    auto* control = r.Held(c.stealthControl);
    if (owner && control && Identify(r, owner) == c.stealthIdentity && r.Read<std::int32_t>(control, "m_stealthCounter", "System.Int32") > 0)
        r.Call(r.Function(control, "RemoveStealthCounter", {}, "System.Void"), control);
    r.Drop(c.stealthControl); r.Drop(c.stealthOwner);
}
void Stealth(Context& c, Runtime& r, Object* data) {
    auto* control = Property(r, data, "controlProperty", ControlType);
    if (!control) return;
    const auto identity = Identify(r, data);
    if (r.Held(c.stealthOwner) != data || c.stealthIdentity != identity || r.Held(c.stealthControl) != control) {
        RestoreStealth(c, r);
        auto ownerRoot = r.Keep(data);
        Root controlRoot{};
        try {
            controlRoot = r.Keep(control);
            r.Call(r.Function(control, "AddStealthCounter", {}, "System.Void"), control);
            c.stealthOwner = ownerRoot; c.stealthControl = controlRoot; c.stealthIdentity = identity;
        } catch (...) { r.Drop(ownerRoot); r.Drop(controlRoot); throw; }
    } else if (r.Read<std::int32_t>(control, "m_stealthCounter", "System.Int32") <= 0)
        r.Call(r.Function(control, "AddStealthCounter", {}, "System.Void"), control);
}
void Energy(Runtime& r, Object* data) {
    auto* alive = Property(r, data, "aliveProperty", AliveType);
    if (!alive) return;
    float value = r.Value<float>(r.Function(alive, "get_maxSp", {}, "System.Single"), alive);
    if (std::isfinite(value) && value > 0) {
        // SetSp(value, false) can return before updating m_sp in server-driven
        // gameplay. Match Kibo's local refill through the validated backing field.
        r.Write(alive, "m_sp", "System.Single", value);
    }
}
void CaptureCooldown(Runtime& r) {
    auto* data = r.Player(); if (!data) return;
    const float time = r.Read<float>(data, "<catchCdTime>k__BackingField", "System.Single");
    const float cooldown = r.Read<float>(data, "m_catchCoolDown", "System.Single");
    r.Write(data, "CatchCDBreakUpdate", "System.Boolean", false);
    if (time > 0.001f || cooldown > 0.001f) {
        float elapsed = std::max(time, cooldown) + 100.0f;
        r.Call(r.Function(data, "UpdateCatchCoolDown", {"System.Single"}, "System.Void"), data, {&elapsed});
        r.Write(data, "<catchCdTime>k__BackingField", "System.Single", 0.0f);
    }
}
void ResetCooldown(Runtime& r, Object* cd) {
    if (!cd) return;
    auto maximum = r.Read<std::int32_t>(cd, "chargeMaxCount", "System.Int32");
    if (maximum > 0) r.Call(r.Function(cd, "set_currentChargeCount", {"System.Int32"}, "System.Void"), cd, {&maximum});
    auto* cls = r.FindClass(BigWorld, "MyFloat");
    std::uint32_t alignment{};
    const auto size = r.api2.il2cpp_class_value_size(cls, &alignment);
    Require(r.api2.il2cpp_class_is_valuetype(cls) && size > 0 && size <= 64, "Cooldown value size is unavailable");
    alignas(16) std::array<std::byte, 64> zero{};
    r.Call(r.Function(cd, "SetCurrentCoolTime", {"Lens.Gameplay.Modules.BigWorld.MyFloat"}, "System.Void"), cd, {zero.data()});
    r.Call(r.Function(cd, "NotifySkillCooldownChanged", {}, "System.Void"), cd);
}
void Sprint(Context& c, Runtime& r, Object* data) {
    auto* skill = Property(r, data, "skillProperty", "Lens.Gameplay.Modules.BigWorld.SkillProperty");
    if (skill) for (std::int32_t slot : {101, 102, 202, 751, 755, 756, 757, 758, 759}) {
        auto* value = r.Call(r.Function(skill, "GetSkillBySlot", {"System.Int32"}, ""), skill, {&slot});
        if (value) ResetCooldown(r, Property(r, value, "coolDown", "Lens.Gameplay.Modules.BigWorld.CoolDown"));
    }
    const auto type = r.TypeName(r.Type(data));
    if (type != "Lens.Gameplay.Modules.BigWorld.MountData" && type != "Lens.Gameplay.Modules.BigWorld.PetData") return;
    ResetCooldown(r, Property(r, data, "dodgeCoolDown", "Lens.Gameplay.Modules.BigWorld.CoolDown"));
    float stamina{};
    if (type == "Lens.Gameplay.Modules.BigWorld.MountData") {
        auto* property = Property(r, data, "mountProperty", "Lens.Gameplay.Modules.BigWorld.BaseMountProperty");
        if (property) stamina = r.Read<float>(property, "<paragliderMaxStamina>k__BackingField", "System.Single");
    } else {
        auto current = r.Read<float>(data, "<paragliderStamina>k__BackingField", "System.Single");
        if (r.Held(c.sprintOwner) != data) { r.Drop(c.sprintOwner); c.sprintOwner = r.Keep(data); c.petStamina = current; }
        c.petStamina = std::max(c.petStamina, current); stamina = c.petStamina;
    }
    c.maximumStamina.store(stamina, std::memory_order_relaxed);
    if (std::isfinite(stamina) && stamina > 0) r.Call(r.Function(data, "SetParagliderStamina", {"System.Single"}, "System.Void"), data, {&stamina});
}
void LeaveBattle(Runtime& r) {
    auto* cls = r.FindClass(BigWorld, "BattleManager");
    // Kibo's native action passes a null optional target. Read the unique concrete
    // reference type from metadata, then validate that complete method shape.
    const Method* candidate{}; std::string parameter;
    void* iterator{};
    while (auto* method = r.api.il2cpp_class_get_methods(cls, &iterator)) {
        const auto* name = r.api.il2cpp_method_get_name(method);
        if (!name || std::strcmp(name, "ForceOutBattle") || r.api.il2cpp_method_get_param_count(method) != 1) continue;
        std::uint32_t implementation{};
        if (!(r.api.il2cpp_method_get_flags(method, &implementation) & 0x10U) || r.view.TypeName(r.api.il2cpp_method_get_return_type(method)) != "System.Void") continue;
        auto* type = r.api2.il2cpp_class_from_type(r.api.il2cpp_method_get_param(method, 0));
        if (!type || r.api2.il2cpp_class_is_valuetype(type)) continue;
        Require(!candidate, "ForceOutBattle has ambiguous reference overloads");
        candidate = method; parameter = r.TypeName(type);
    }
    Require(candidate != nullptr, "ForceOutBattle reference shape is unavailable");
    r.Call(r.Function(cls, "ForceOutBattle", {parameter.c_str()}, "System.Void", true), nullptr, {nullptr});
}
CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, *c.core, *c.metadata, c.cache);
        c.gameThread.store(GetCurrentThreadId(), std::memory_order_release);
        Settings settings;
        { std::scoped_lock guard(c.lock); settings = c.effective; }
        if (!c.running.load()) settings = {};
        const auto now = Clock::now();
        if (!settings.infiniteSprint) c.sprintEnabled.store(false, std::memory_order_release);
        if (!settings.stealth && c.stealthControl) Run(c, "stealth restore", [&]{ RestoreStealth(c, r); });
        if (!settings.passiveMonsters && !c.passives.empty()) Run(c, "monster restore", [&]{ RestorePassives(c, r); });
        if (now >= c.nextApply) {
            c.nextApply = now + std::chrono::milliseconds(100);
            if (settings.captureNoCooldown) Run(c, "capture cooldown", [&]{ CaptureCooldown(r); });
            if (settings.stealth || settings.infiniteEnergy || settings.infiniteSprint) Run(c, "controlled entity", [&]{
                auto* data = r.Controlled();
                if (!data) { c.controlledData.store(0); c.sprintEnabled.store(false); return; }
                if (r.Held(c.controlledOwner) != data) { r.Drop(c.controlledOwner); c.controlledOwner = r.Keep(data); }
                c.controlledData.store(reinterpret_cast<std::uintptr_t>(data), std::memory_order_release);
                if (settings.infiniteSprint) c.sprintEnabled.store(Run(c, "sprint hooks", [&]{ EnsureSprintHooks(c, r); }));
                if (settings.stealth) Run(c, "stealth", [&]{ Stealth(c, r, data); });
                if (settings.infiniteEnergy) Run(c, "energy", [&]{ Energy(r, data); });
                if (settings.infiniteSprint && c.sprintEnabled.load()) Run(c, "sprint", [&]{ Sprint(c, r, data); });
            });
            if (settings.passiveMonsters) Run(c, "monster properties", [&]{ Monsters(c, r, settings); });
        }
        const auto actions = c.actions.exchange(0);
        if (actions & 1) Run(c, "leave battle", [&]{ LeaveBattle(r); });
        if ((settings.ringKill || settings.ringGuard) && now >= c.nextRing) {
            c.nextRing = now + std::chrono::milliseconds(static_cast<int>(settings.ringInterval * 1000));
            Run(c, "kibo ring", [&]{
                // A package profile error stops knockdown only; guarding needs no damage data.
                c.ring.Pass(*api, settings.ringKill != 0 && c.ringProfileError.empty(), settings.ringGuard != 0, settings.ringHits, c.ringDamage);
                Require(!settings.ringKill || c.ringProfileError.empty(), c.ringProfileError);
            });
        }
        if (c.ringDamage.Owned()) Run(c, "ring damage cleanup", [&]{ c.ringDamage.Stop(*api); });
        if (!settings.ringGuard && c.ring.Owned()) Run(c, "ring restore", [&]{ c.ring.Release(*api); });
        if (!settings.infiniteSprint) { r.Drop(c.sprintOwner); c.petStamina = 0; c.maximumStamina.store(0); }
        if (!settings.infiniteSprint) { c.controlledData.store(0); r.Drop(c.controlledOwner); }
        return Ok();
    } catch (const std::exception& e) { Report(c, "runtime", e.what()); return Status(CABBIRD_STATUS_V1_UNAVAILABLE); }
    catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Restore(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, *c.core, *c.metadata, c.cache);
        RestoreStealth(c, r); RestorePassives(c, r); r.Drop(c.sprintOwner); r.Drop(c.controlledOwner); c.controlledData.store(0);
        // Pending damage elements and ring guards are released independently.
        std::exception_ptr first;
        const auto attempt = [&](auto&& release) { try { release(); } catch (...) { if (!first) first = std::current_exception(); } };
        attempt([&]{ c.ringDamage.Stop(*api); });
        attempt([&]{ c.ring.Release(*api); });
        if (first) std::rethrow_exception(first);
        return Ok();
    } catch (const std::exception& e) { Report(c, "restore", e.what()); return Status(CABBIRD_STATUS_V1_FAILED); }
    catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const bool holdsReleased = c.hotkeys.ReleaseHolds();
        c.running.store(false); c.sprintEnabled.store(false);
        if (c.passives.empty() && !c.stealthOwner && !c.sprintOwner && !c.controlledOwner && !c.ringDamage.Owned() && !c.ring.Owned()) {
            return holdsReleased ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        }
        const auto restored = c.il2cpp->with_runtime_v2(c.il2cpp->user, Restore, &c);
        return holdsReleased ? restored : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        { std::scoped_lock guard(c.lock); c.effective = c.settings; }
        CabbirdWindowStateV1 window{sizeof(window)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user,c.window,&window)) || !window.open)
            c.hotkeys.CancelCapture();
        c.hotkeys.Update();
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, Tick, &c));
    } catch (...) {}
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) { c.hotkeys.CancelCapture(); return; }
        struct End { Context& c; ~End(){ static_cast<void>(c.windows->end(c.windows->user, c.window)); } } end{c};
        if (!visible) { c.hotkeys.CancelCapture(); return; }
        c.hotkeys.DrawTabbed(c.ui, c.text.Text("tab.features", "Features"), [&] {
            Settings settings;
            { std::scoped_lock guard(c.lock); settings = c.settings; }
            const auto before = settings;
            auto checkbox = [&](const char* key, const char* english, int& value){ c.ui->checkbox(c.ui->user, StringView(c.text.Text(key, english)), &value); };
            checkbox("settings.energy", "Infinite energy", settings.infiniteEnergy);
            checkbox("settings.stealth", "Stealth", settings.stealth);
            checkbox("settings.capture_cd", "No capture cooldown", settings.captureNoCooldown);
            checkbox("settings.passive", "Passive monsters", settings.passiveMonsters);
            checkbox("settings.sprint", "Infinite sprint", settings.infiniteSprint);
            if (c.ui->button(c.ui->user, StringView(c.text.Text("action.leave", "Leave battle")), 0, 0)) c.actions.fetch_or(1);
            c.ui->separator(c.ui->user);
            checkbox("settings.ring_kill", "Kibo ring (NPC): knock out the opponents", settings.ringKill);
            checkbox("settings.ring_guard", "Kibo ring (NPC): our fighters take no damage", settings.ringGuard);
            c.ui->slider_float(c.ui->user, StringView(c.text.Text("settings.ring_interval", "Ring interval (s)")), &settings.ringInterval, 0.2f, 2);
            c.ui->input_uint32(c.ui->user, StringView(c.text.Text("settings.ring_hits", "Ring hits per opponent")), &settings.ringHits, 1, 4);
            settings.ringHits = std::clamp(settings.ringHits, 1U, 64U);
            EditSettings(c,before,settings);
        });
    } catch (...) {}
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        const auto il2cpp = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp = il2cpp && il2cpp->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? il2cpp.get() : nullptr;
        c->metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->hooks = Query<CabbirdUnityMethodHookServiceV1>(host, CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->core->read_memory || !UiAvailable(c->ui) ||
            !c->ui->button || !c->windows || !c->windows->register_window || !c->windows->release_window || !c->windows->begin || !c->windows->end || !c->windows->state ||
            !c->il2cpp || !c->il2cpp->with_runtime_v2 || !c->metadata || !c->metadata->resolve_instance_field ||
            !c->player || !c->player->snapshot ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup ||
            !c->hooks || !c->hooks->create || !c->hooks->refresh || !c->hooks->release || !c->hooks->begin_callback || !c->hooks->end_callback)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto status = c->config.Bind(host, "combat-tools-settings", Schema());
        if (!Succeeded(status)) return status;
        try { if (auto value = c->config.Read()) { auto loaded = value->get<Settings>(); if (Valid(loaded)) c->settings = loaded; } } catch (...) {}
        c->effective = c->settings;
        const auto hotkeys = BindHotkeys(*c,host);
        if (!Succeeded(hotkeys)) return hotkeys;
        const auto ringProfile = LoadProfile(Host(host),"compatibility.profile.json",
            {"ap","GameAssembly.dll","il2cpp","cabbird.combat.ring.v1"});
        if (ringProfile) {
            try {
                const auto& profile = ringProfile.value();
                c->ringDamage.Configure({profile.Value("elementId",INT32_MAX),profile.Value("formulaId",INT32_MAX)});
            } catch (const std::exception& error) { c->ringProfileError = error.what(); }
        } else c->ringProfileError = ringProfile.error();
        const auto cleanup = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        *output = c.release(); return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        const auto title = c.text.Text("window.title", "Combat Tools");
        CabbirdWindowSpecV1 spec{}; spec.struct_size = sizeof(spec); spec.id = StringView("combat-tools"); spec.title = StringView(title);
        spec.initial_width = 400; spec.initial_height = 500; spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) { activeContext.store(&c, std::memory_order_release); c.running.store(true); }
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.running.store(false);
        const bool hotkeysSaved = c.hotkeys.Stop();
        const bool settingsSaved = c.config.Stop();
        auto result = hotkeysSaved && settingsSaved ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        for (auto& hook : c.methodHooks) if (hook.info.handle.id) {
            const auto status = c.hooks->release(c.hooks->user, hook.info.handle);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) hook.info.handle = {}; else result = status;
        }
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {}; else result = status;
        }
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.cleanup = {}; else result = status;
        }
        if (Succeeded(result)) activeContext.store(nullptr, std::memory_order_release);
        return result;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept { try { delete static_cast<Context*>(raw); } catch (...) {} }
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR, StringView("cabbird.combat-tools"),
        StringView("Combat Tools"), StringView("Cabbird / Sakuya"), StringView("1.2.0"), Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
