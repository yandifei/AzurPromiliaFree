// Keep One HP -- hold monsters at one drop of HP so nothing dies.
//
// Two lock channels exist in the game:
//
//  * AliveProperty.AddLockHpData(lower, upper, total): a local dictionary entry
//    consulted by CombatNumericalCalculationUtility.ChangeHP. It is enough for
//    ordinary monsters, whose damage is settled on this client.
//  * LockHpElement: the game's own HP-lock element (the "friend dumpling" food
//    grants it). The element executes AddLockHpData on its target and keeps the
//    lock id in m_lockHpId, and because it is a real element it is registered on
//    the target's ElementProperty and synchronized like any other battle element.
//
// Multi-phase bosses take their HP from the server (ObjBattlePhaseInfo ->
// MultipleHpInfoHandler.ApplyServerPhaseHp -> AliveProperty.SetHp). SetHp does
// not consult the local lock dictionary, so a raw AddLockHpData lock is
// overwritten on the next server phase update -- the "boss only stays locked for
// a few seconds" report. Bosses therefore go through the element channel; the
// raw channel stays as the local fallback and as the normal/special path.

#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/plugin_support/native_runtime.hpp"

#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/interop.h"
#include "cabbird/sdk/services/unity_metadata.h"
#include "cabbird/sdk/services/platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace cabbird::sdk;
using cabbird::plugins::native::Require;
using Object = CabbirdIl2CppObjectV1;
using Class = CabbirdIl2CppClassV1;
using Runtime = cabbird::plugins::native::Runtime;
using Clock = std::chrono::steady_clock;

constexpr auto kSettingsId = "keep-one-hp-settings";
// Every field except `enabled` is optional so a document written by an earlier
// release keeps loading after the category switches and interval were added. The
// excludeBoss/only* keys are accepted and ignored: they belonged to the earlier
// negative filters and are dropped on the first save.
constexpr const char* kSchema = R"({"type":"object","additionalProperties":false,"required":["enabled"],"properties":{"enabled":{"type":"boolean"},"interval":{"type":"integer","minimum":10,"maximum":5000},"boss":{"type":"boolean"},"rare":{"type":"boolean"},"normal":{"type":"boolean"},"excludeBoss":{"type":"boolean"},"onlyFlash":{"type":"boolean"},"onlyColor":{"type":"boolean"},"onlyColorful":{"type":"boolean"}}})";

constexpr std::uint32_t kMinimumInterval = 10, kMaximumInterval = 5000, kDefaultInterval = 300;

// Managed identities. Only full-name/type/size validated metadata is used; this
// plugin carries no offset profile of its own.
constexpr const char* kManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
constexpr const char* kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
constexpr const char* kEntity = "Lens.Gameplay.Modules.BigWorld.Entity";
constexpr const char* kData = "Lens.Gameplay.Modules.BigWorld.BaseData";
constexpr const char* kAliveProperty = "Lens.Gameplay.Modules.BigWorld.AliveProperty";
constexpr const char* kElementProperty = "Lens.Gameplay.Modules.BigWorld.ElementProperty";
constexpr const char* kBaseElement = "Lens.Gameplay.Modules.BigWorld.BaseElement";
constexpr const char* kLockHpElement = "Lens.Gameplay.Modules.BigWorld.LockHpElement";
constexpr const char* kEntityType = "Lens.Gameplay.Modules.BigWorld.EEntityType";
constexpr const char* kCampType = "Lens.Gameplay.Modules.BigWorld.ECampType";
constexpr const char* kAliveState = "Lens.Gameplay.Modules.BigWorld.EEntityAliveState";
constexpr const char* kSpecialType = "Lens.Gameplay.Modules.BigWorld.EMonsterSpecialType";
constexpr const char* kMonsterType = "Lens.Gameplay.Modules.BigWorld.EMonsterType";
constexpr const char* kMonsters =
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr const char* kInt = "System.Int32";

// HP lock band in ten-thousandths of the maximum HP.
constexpr std::int32_t kFloor = 1;
// BOSS floor: 100 = 1 percent (user requirement, do not change).
constexpr std::int32_t kCeiling = 10000;
// ---- 1:1 dumpling chain switches (2026-12-31 13:10) ------------------------
// The real dumpling only registers a percent lock (AddLockHpData); it does not
// write HP back and does not block any death/removal callback. Keeping those
// self-made patches is what produced the bar bouncing up and down, the duplicate
// bosses and the one-shot kills. Everything below is now off so the behaviour
// can be compared against a real dumpling.
constexpr bool kA2WriteBack = false;
constexpr bool kBlockDeath = false;
constexpr bool kBlockRemoval = false;
// Native-lock mode (2026-12-31 15:30, user's architecture): rely on the lock the
// game itself attaches through the injected 601500100 buff (600087, 9 %), and
// stop creating/forcing our own LockHpElement. Per-category switches are then
// implemented purely by removing the native lock from disabled targets.
// 2026-12-31 16:40: back to PER-TARGET lock elements. The "global buff + remove
// per entity" design was rejected by the user for a fatal reason: while the buff
// is up, every hit on a disabled category gets locked at settlement and removing
// the lock afterwards cannot restore that hit. So the plugin creates the lock
// element only on the targets whose category is enabled, and never injects the
// player buff.
// TEST MODE (16:5x protocol): do not create our own 705283762 on targets, so the
// only element that can appear on the BOSS during the test comes from the game.
// 2027-01-01 05:28: the injected 601500101 element carries the DEFAULT struct
// (lock=100/0/1, high=0), so it registers but does not clamp. Re-enable EnsureLock:
// it finds the existing LockHpElement (our 601500101) and applies
// SetLockPercent(floor, 10000, true) + Execute, which is what actually holds HP.
constexpr bool kUseNativeBuffLock = false;
constexpr bool kInjectGlobalBuff = false;
// PROBE MODE (2026-12-31 16:50, user request): temporarily inject the dumpling
// buff AND keep the per-target locks, so the element chain that gives a BOSS its
// lock element can be traced with the existing hooks:
//   setChild:  parentCfg=<buff> childCfg=<lock> childExec=<target>
//   parseChild: parentCfg=<buff> childCfg=<lock>
//   lockExec:  cfg=600087 attacker/execute/source=<target> low=<floor>
// Set back to false once the chain is understood.
// Player-buff injection is now disabled entirely (user 03:4x): protection is
// applied per target with 601500101, so the player never carries 601500100 and
// a disabled category can never be locked.
constexpr bool kProbeDumplingChain = false;
// Test mode (user 16:5x): the buff is injected only while at least one category
// switch is ON, so "all switches off" guarantees the player carries no buff and
// the BOSS baseline dump is clean. Set from Settings every lock pass.
std::atomic_bool g_any_category_enabled{false};
// Lock element used for every protected target. Measured on a clean baseline
// (2027-01-01 03:15, entity 90979): after the first hit the target gained
// 601500101:LockHpElement, which is the dumpling's own lock element.
// No file switch any more: the game directory must stay clean of our probe files.
constexpr std::int32_t kTargetLockConfigId = 601500101;
// Per-target injection cooldown. Without it the plugin re-created the element on
// every pass: measured 06:30-06:32, lockReset fired with lockId 279/280/... and
// later 402/403/531/532/534/535/659/875, i.e. dozens of stale elements all being
// reset at once (the same accumulation that crashed the game earlier).
std::mutex g_inject_cooldown_mutex;
std::map<std::int32_t, Clock::time_point> g_inject_cooldown;
constexpr auto kInjectCooldown = std::chrono::seconds(15);
bool InjectCooldownOk(std::int32_t entity) {
    std::scoped_lock guard(g_inject_cooldown_mutex);
    if (g_inject_cooldown.size() > 256) g_inject_cooldown.clear();
    auto& last = g_inject_cooldown[entity];
    const auto now = Clock::now();
    if (last != Clock::time_point{} && now - last < kInjectCooldown) return false;
    last = now;
    return true;
}
// Temporary scan dump (see the loop): prints every monated handle with its raw
// properties so a species that never gets classified can still be identified.
constexpr bool kScanDump = false;
std::uint32_t g_last_handle_count = 0xFFFFFFFFu;
// Warm-up: do not inject during the first seconds after the plugin loads.
// Measured twice (13:51 with mode 100, 14:1x with 601500100 only): the game
// crashed when the injection fired right as the world was loading, then ran
// fine after the next login. Injecting only after the element system has
// settled avoids that.
// Warm-up disabled (15:55 user request): the earlier "crash on login" was stale
// code running after a DLL swap without a full game restart, not injection
// timing. Keeping this at 0 makes protection available immediately.
constexpr auto kInjectWarmup = std::chrono::seconds(0);
// Namespace scope on purpose: function-local statics (even trivial ones such as
// std::atomic) pull in MSVC's thread-safe-init guard, which needs TLS, and the
// loader rejects the whole plugin with "unsupported-static-tls"
// (measured 14:43:38, plugin could not even be enabled).
std::atomic<std::int64_t> g_last_enabled_ms{0};
// Which category the player last DEALT DAMAGE to. The board state ("a boss is
// somewhere in AOI") is the wrong trigger: with the buff up every hit on a
// disabled category gets locked at settlement, and removing the lock afterwards
// cannot undo that hit (user 16:2x). So the buff follows the last hit instead.
std::atomic<std::int64_t> g_last_hit_enabled_ms{0};
std::atomic<std::int64_t> g_last_hit_disabled_ms{0};
// Release requests for targets whose category is not enabled. Filled from the
// damage hook (no Runtime available there) and drained by the lock pass.
constexpr std::uint32_t kReleaseQueueSize = 64;
std::atomic<std::int32_t> g_release_queue[kReleaseQueueSize]{};
std::atomic<std::uint32_t> g_release_queue_pos{0};
void QueueLockRelease(std::int32_t id) {
    if (id <= 0) return;
    g_release_queue[g_release_queue_pos.fetch_add(1, std::memory_order_relaxed) %
        kReleaseQueueSize].store(id, std::memory_order_relaxed);
}
int g_last_boss_setting = -1;
int g_last_rare_setting = -1;
int g_last_normal_setting = -1;
Clock::time_point g_warmup_start{};
// The element channel is retried at this pace after a failure so a game-side
// refusal cannot spawn one element per pass.
constexpr auto kElementRetryDelay = std::chrono::seconds(5);

struct Settings {
    int enabled{};
    std::uint32_t interval{kDefaultInterval};
    int boss{1};
    int rare{1};
    int normal{1};
    bool operator==(const Settings&) const = default;
};

enum class Category : std::int32_t { Normal, Special, Boss };

// EMonsterSpecialType, resolved by name: Normal / Color / Flash / FlashAndColor /
// Colorful / FlashAndColorful.
struct Rarity {
    std::int32_t normal{}, color{}, flash{}, flash_color{}, colorful{}, flash_colorful{};
};
// One target can own both channels: `element` is the game element created by
// LockHpElement.LockHp (unique id) and `element_lock` is the lock id it owns;
// `lock` is a raw AddLockHpData id used when the element path is unavailable.
struct Held {
    std::int32_t entity{};
    std::int32_t version{};
    std::int32_t lock{};
    // Per-HP-bar lock (AddLockHpData total=false -> AliveProperty.lockHpPercent).
    // A multi-bar boss (hpCount=2) drains its current bar to 0 with only the
    // total lock in place, which is exactly what was measured at 04:23:40.
    std::int32_t lock_bar{};
    std::int32_t element_lock{};
    std::uint64_t element{};
    std::int32_t category{};
    std::int32_t index{};
    bool total{};
    Clock::time_point asserted{};
    Clock::time_point element_retry{};
};
struct State {
    std::map<std::int32_t, Held> held;
    cabbird::plugins::native::Cache cache;
    bool enums_ready{};
    std::int32_t alive{};
    std::int32_t boss{};
    std::int32_t monster_boss{};
    std::set<std::int32_t> kinds;
    std::set<std::int32_t> camps;
    Rarity rarity;
};
struct PassRequest {
    State* state{};
    Settings settings{};
};

const CabbirdCoreServiceV1* g_core{};
const CabbirdUiServiceV1* g_ui{};
const CabbirdIl2CppServiceV2* g_il2cpp{};
const CabbirdConfigServiceV1* g_config{};
const CabbirdJsonServiceV1* g_json{};
const CabbirdGameLifecycleServiceV1* g_lifecycle{};
const CabbirdNotificationsServiceV1* g_notify{};
cabbird::sdk::Localizer g_text;
cabbird::sdk::ConfigSaveQueue g_save;
cabbird::plugins::FeatureHotkeys g_hotkeys;
State g_state;
std::mutex g_lock;
Settings g_settings;   // desired, persisted
Settings g_effective;  // applied this frame (a held hotkey may override it)
std::atomic_bool g_running{};
std::atomic<std::uint32_t> g_locked{};
std::atomic_bool g_failed{};
std::atomic_bool g_element_logged{};
std::atomic_bool g_set_hp_logged{};
std::mutex g_log_mutex;
std::set<std::uint64_t> g_logged_locks;
// Bosses whose death callback this plugin dropped. ShouldBlockRemoval consults
// this so only a death-suppressed boss is kept in the world; a boss the game
// spawns and removes on its own (measured 10:23:34, entity 92082 alive 1.5 s)
// is left alone. Value: (when suppressed, how many removals already blocked).
std::mutex g_suppress_mutex;
std::map<std::int32_t, std::pair<Clock::time_point, std::uint32_t>> g_suppress;
std::set<std::int32_t> g_released;
void NoteDeathSuppressed(std::int32_t id) {
    if (id <= 0) return;
    std::scoped_lock guard(g_suppress_mutex);
    // A boss that was already released must stay released, otherwise the ghost
    // is re-suppressed on the next lock pass and never goes away.
    if (g_released.count(id) != 0) return;
    if (g_suppress.size() > 32) g_suppress.clear();
    g_suppress[id] = {Clock::now(), 0};
}
void LogOnce(std::uint64_t key, const std::string& message) {
    try {
        std::scoped_lock guard(g_log_mutex);
        if (!g_logged_locks.insert(key).second) return;
        if (g_core && g_core->log)
            g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
    } catch (...) {}
}
std::atomic_bool g_element_fallback_logged{};
bool g_applied{};
bool g_reported_enabled{};
CabbirdGenerationHandleV1 g_cleanup{};
Clock::time_point g_next_pass{};
std::mutex g_status_mutex;
std::string g_status;

CabbirdStatusV1 Status(std::uint32_t code) { return {code, 0, {}}; }
CabbirdStatusV1 Success() { return Status(CABBIRD_STATUS_V1_OK); }
void Publish(const char* key, const char* fallback, std::string_view detail = {}) {
    try {
        const std::string_view values[]{detail};
        auto text = g_text.Format(key, fallback, values);
        std::scoped_lock lock(g_status_mutex);
        if (g_status == text) return;
        g_status = std::move(text);
        if (g_core && g_core->log)
            g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(g_status));
    } catch (...) {}
}
std::string StatusDetail(CabbirdStatusV1 status) {
    const auto code = std::to_string(status.code);
    const std::string message = status.message.data
        ? std::string(status.message.data, status.message.size) : std::string{};
    const std::string_view values[]{code, message};
    return g_text.Format("status.detail", "code {0}: {1}", values);
}
CabbirdByteSpanV1 Bytes(std::string_view text) {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}
struct JsonNode {
    CabbirdGenerationHandleV1 handle{};
    ~JsonNode() { if (handle.id && g_json) static_cast<void>(g_json->release(g_json->user, handle)); }
};

// Reports a switch change, so a bound hotkey visibly proves it fired without the
// window being open.
void NotifyEnabled(bool enabled) {
    if (!g_notify || !g_notify->post) return;
    try {
        const auto title = g_text.Text("notify.title", "Keep One HP");
        const auto body = g_text.Text(enabled ? "notify.enabled" : "notify.disabled",
            enabled ? "Lock is on" : "Lock is off");
        CabbirdGenerationHandleV1 handle{};
        static_cast<void>(g_notify->post(g_notify->user, CABBIRD_NOTIFICATION_V1_INFO,
            StringView(title), StringView(body), 2000, &handle));
    } catch (...) {}
}

// ---------------------------------------------------------------------------
// Managed access (Game thread only, inside one with_runtime callback)
// ---------------------------------------------------------------------------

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

bool EntityAlive(Runtime& r, Object* data, std::int32_t alive_state) {
    return Get<std::int32_t>(r, data, "aliveState", kAliveState) == alive_state;
}

bool EntityDead(Runtime& r, std::int32_t entity) {
    auto value = entity;
    return r.Value<bool>(r.Invoke(
        r.Method(kManager, "IsEntityDead", "System.Boolean", {kInt}, true), nullptr, {&value}));
}

Object* AlivePropertyOf(Runtime& r, Object* data) {
    return Property(r, data, "aliveProperty", kAliveProperty);
}
Object* ElementPropertyOf(Runtime& r, Object* data) {
    return Property(r, data, "elementProperty", kElementProperty);
}

// Resolves the entity/camp/alive/special enumerators once. A miss stops the pass
// instead of guessing numeric values: an unknown enum would either lock allies or
// nothing at all.
void ResolveEnums(Runtime& r, State& state) {
    if (state.enums_ready) return;
    state.alive = r.Enum(kAliveState, "Alive");
    state.boss = r.Enum(kEntityType, "KiBoBoss");
    // Wild bosses such as the "iron mane overlord" are EEntityType.Monster with
    // EMonsterType.BOSS; the KiBoBoss entity type only covers the Kibo-duel boss.
    state.monster_boss = r.Enum(kMonsterType, "BOSS");
    for (const char* name : {"Monster", "KiBoMonster", "KiBoBoss"})
        state.kinds.insert(r.Enum(kEntityType, name));
    for (const char* name : {"Monster", "Monster2"})
        state.camps.insert(r.Enum(kCampType, name));
    state.rarity.normal = r.Enum(kSpecialType, "Normal");
    state.rarity.color = r.Enum(kSpecialType, "Color");
    state.rarity.flash = r.Enum(kSpecialType, "Flash");
    state.rarity.flash_color = r.Enum(kSpecialType, "FlashAndColor");
    state.rarity.colorful = r.Enum(kSpecialType, "Colorful");
    state.rarity.flash_colorful = r.Enum(kSpecialType, "FlashAndColorful");
    state.enums_ready = true;
}

// Three chains, one per monster family:
//   Boss    - server phase HP; element channel is mandatory, 5% floor.
//   Special - shiny/colour/starry wild Kibo; one unit floor, element channel
//             keeps the lock registered while the capture flow runs.
//   Normal  - ordinary wild Kibo; one unit floor, raw channel is enough and the
//             element channel is added when it is available.
Category CategoryOf(const State& state, std::int32_t kind, std::int32_t special,
                    std::int32_t monster_type) {
    if (kind == state.boss || monster_type == state.monster_boss) return Category::Boss;
    return special == state.rarity.normal ? Category::Normal : Category::Special;
}
// Extra variant signals, same ones the GlobalExtermination plugin uses to protect
// 特殊奇波 (see its README: SpecialTypeParam / IsFlash / ColorfulId).
// Any hit here upgrades the target to Category::Special.
// Variant signals, read the same way the GlobalExtermination plugin does it
// (see its InfoOf): SpecialTypeParam, IsFlash, ColorfulId, SpecialParam.
// Each read is tolerant because the packing differs per build (Nullable<UInt32>
// in some, plain Int32 in others) -- a failed read must not be treated as
// "definitely normal", which is what made 特殊奇波 unclassifiable at 04:0x.
struct VariantSignals {
    std::int32_t special{};     // SpecialTypeParam (0 = Normal)
    bool flash{};
    std::int32_t colorful{};    // ColorfulId
    std::int32_t specialParam{};// SpecialParam (special colour)
    bool special_read{};
};
VariantSignals ReadVariantSignals(Runtime& r, Object* data) {
    VariantSignals out{};
    // SpecialTypeParam is an enum (EMonsterSpecialType), not System.Int32 -- a
    // read typed as Int32 always threw, which is why every target logged read=0
    // and no variant was ever recognised (measured 04:35).
    try {
        out.special = Get<std::int32_t>(r, data, "SpecialTypeParam", kSpecialType);
        out.special_read = true;
    } catch (...) {}
    try {
        out.flash = Get<bool>(r, data, "IsFlash", "System.Boolean");
    } catch (...) {}
    try {
        out.colorful = Get<std::int32_t>(r, data, "ColorfulId", kInt);
    } catch (...) {
        try {
            out.colorful = static_cast<std::int32_t>(
                Get<std::uint32_t>(r, data, "ColorfulId", "System.UInt32"));
        } catch (...) {}
    }
    try {
        out.specialParam = Get<std::int32_t>(r, data, "SpecialParam", kInt);
    } catch (...) {}
    return out;
}
bool LooksSpecial(const VariantSignals& s) {
    // EMonsterSpecialType is 0 Normal + variants 1..5 (Color, Flash,
    // FlashAndColor, Star, StarAndFlash).
    if (s.special >= 1 && s.special <= 5) return true;
    if (s.special != 0) return true;
    return s.flash || s.colorful > 0 || s.specialParam > 0;
}
// petId of the species this entity belongs to. The endangered species
// (星云伊欧 500220, 绒心布里尼 500313) are identified by petId in the game's own
// pet table, NOT by configId -- GlobalExtermination reads it the same way
// (data.config -> get_petId). Their monster configId is an ordinary 310xxx.
std::int32_t PetIdOf(Runtime& r, Object* data) {
    try {
        // The config is exposed through the getter `get_config` (GlobalExtermination
        // reads it the same way). Reading a field called "config" returns null,
        // which is why every target logged petId=0 (measured 05:09).
        Object* config = nullptr;
        // MonsterData.get_config() returns the concrete table type
        // `Azur.Gameplay.Table.TDEnemy` (dump 0x600CC99), so the method must be
        // resolved with that exact return type -- "@ref" never matches and the
        // read silently failed (petId=0 for every entity, 05:09-05:23).
        try {
            config = r.Invoke(r.Method(ClassOf(r, data), "get_config",
                "Azur.Gameplay.Table.TDEnemy"), data);
        } catch (...) {}
        if (config == nullptr) {
            try { config = r.Invoke(r.Method(ClassOf(r, data), "get_config", "@ref"), data); }
            catch (...) {}
        }
        if (config == nullptr) {
            try { config = r.Ref(data, "config", "@ref"); } catch (...) {}
        }
        if (config == nullptr) return 0;
        auto* getter = r.Method(ClassOf(r, config), "get_petId", kInt);
        return r.Value<std::int32_t>(r.Invoke(getter, config));
    } catch (...) {}
    return 0;
}
// PROBE (2026-12-31 16:5x): dump EVERY element on a target instead of assuming
// which config id the buff attaches. "What element does 601500100 put on a boss"
// must be answered by this dump, not by an old log line.
std::mutex g_target_dump_mutex;
std::map<std::int32_t, Clock::time_point> g_target_dump_last;
void DumpTargetElements(Runtime& r, Object* data, std::int32_t entity) {
    try {
        if (data == nullptr) return;
        {
            std::scoped_lock guard(g_target_dump_mutex);
            auto& last = g_target_dump_last[entity];
            if (last != Clock::time_point{} &&
                Clock::now() - last < std::chrono::seconds(2))
                return;
            last = Clock::now();
            if (g_target_dump_last.size() > 64) g_target_dump_last.clear();
        }
        auto* elements = ElementPropertyOf(r, data);
        if (elements == nullptr) return;
        for (const char* getter : {"get_existElements", "get_injectedElements"}) {
            auto* list = r.Invoke(r.Method(ClassOf(r, elements), getter, "@ref"), elements);
            std::string line;
            std::int32_t count = 0;
            for (auto* el : r.Items(list, 64)) {
                try {
                    const auto name = r.View().TypeName(
                        r.Api().v1.il2cpp_class_get_type(ClassOf(r, el)));
                    const auto cfg = *reinterpret_cast<const std::int32_t*>(
                        static_cast<const std::uint8_t*>(
                            static_cast<const void*>(el)) + 0xD8);
                    const auto uid = *reinterpret_cast<const std::uint64_t*>(
                        static_cast<const std::uint8_t*>(
                            static_cast<const void*>(el)) + 0xB0);
                    // Compact form (cfg:Type, no uid) so a boss with ~40 elements
                    // fits in one log line; the uid is not needed for the diff.
                    (void)uid;
                    auto short_name = name;
                    const auto dot = short_name.find_last_of('.');
                    if (dot != std::string::npos) short_name = short_name.substr(dot + 1);
                    if (line.size() < 2000)
                        line += std::to_string(cfg) + ":" + short_name + " ";
                    ++count;
                } catch (...) {}
            }
            if (g_core && g_core->log) {
                const auto msg = std::string("targetElems: entity=") +
                    std::to_string(entity) + " list=" + getter +
                    " n=" + std::to_string(count) + " " + line;
                g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    StringView(msg));
            }
        }
    } catch (...) {}
}

constexpr std::int32_t kPolicyBossFloor = 100;   // BOSS 1% (user requirement)
// ---- per-category protection policy (module boundary) ----------------------
// One place that answers "does this category get protected, and at what floor".
// Everything else (target selection, injection gating, element lock) reads the
// policy instead of hard-coding category checks.
struct CategoryPolicy {
    bool enabled;
    std::int32_t floor;   // ten-thousandths
};
CategoryPolicy PolicyFor(Category category, const Settings& settings) {
    switch (category) {
        case Category::Boss:
            return {settings.boss != 0, kPolicyBossFloor};
        case Category::Special:
            return {settings.rare != 0, kFloor};
        case Category::Normal:
        default:
            return {settings.normal != 0, kFloor};
    }
}
bool Wanted(Category category, const Settings& settings) {
    return PolicyFor(category, settings).enabled;
}

std::int32_t FloorOf(Category category) {
    return category == Category::Boss ? kPolicyBossFloor : kFloor;
}

std::int32_t LockPercent(Runtime& r, Object* property, bool total) {
    return Get<std::int32_t>(r, property, total ? "lockTotalHpPercent" : "lockHpPercent", kInt);
}

void RemoveLock(Runtime& r, Object* property, std::int32_t id) {
    auto value = id;
    r.Invoke(r.Method(ClassOf(r, property), "RemoveLockHpData", "System.Void", {kInt}),
        property, {&value});
}
// Remove every 601500101 lock from ONE target.
// FreeElementByConfigID alone did NOT clear a target's lock (measured 06:10:
// entity 90701 still carried eid=601500101 dur=0.0 after the release ran), so the
// lock is also撤销 through its own lock id: LockHpElement.m_lockHpId is at 0x240
// and AliveProperty.RemoveLockHpData(lockId) drops the effect immediately.
void ReleaseTargetLock(Runtime& r, Object* data, std::int32_t entity) {
    try {
        auto* property = AlivePropertyOf(r, data);
        auto* elements = ElementPropertyOf(r, data);
        if (elements != nullptr) {
            for (const char* getter : {"get_existElements", "get_injectedElements"}) {
                auto* list = r.Invoke(r.Method(ClassOf(r, elements), getter, "@ref"), elements);
                for (auto* el : r.Items(list, 160)) {
                    const auto name = r.View().TypeName(
                        r.Api().v1.il2cpp_class_get_type(ClassOf(r, el)));
                    if (name.find("LockHpElement") == std::string::npos) continue;
                    const auto cfg = *reinterpret_cast<const std::int32_t*>(
                        static_cast<const std::uint8_t*>(
                            static_cast<const void*>(el)) + 0xD8);
                    if (cfg != kTargetLockConfigId) continue;
                    if (property != nullptr) {
                        const auto lock_id = *reinterpret_cast<const std::int32_t*>(
                            static_cast<const std::uint8_t*>(
                                static_cast<const void*>(el)) + 0x240);
                        if (lock_id > 0) {
                            try { RemoveLock(r, property, lock_id); } catch (...) {}
                        }
                    }
                }
            }
        }
        // Best effort: also ask the element system to free that config on this
        // entity (works for the player, harmless elsewhere).
        try {
            auto* elementSystem = r.Class("Lens.Gameplay.Modules.BigWorld.AliveElementSystem");
            if (elementSystem != nullptr) {
                auto* release = r.Method(elementSystem, "FreeElementByConfigID", "System.Void",
                    {"System.Int32", "System.Int32"}, true);
                std::int32_t cfg = kTargetLockConfigId;
                std::int32_t who = entity;
                r.Invoke(release, nullptr, {&cfg, &who});
            }
        } catch (...) {}
    } catch (...) {}
}

Object* FindElement(Runtime& r, Object* data, std::uint64_t unique) {
    auto* property = ElementPropertyOf(r, data);
    if (!property) return nullptr;
    return r.Invoke(r.Method(ClassOf(r, property), "GetExistByUniqueId", kBaseElement,
        {"System.UInt64"}, false), property, {&unique});
}

// Confirmed in-game (hook capture + self->entity resolution): the dumpling's
// lock is a plain AliveProperty.AddLockHpData(100, 0, true) that stays resident
// for the buff's lifetime and clamps the target at 1% total HP.
//   * AddLockHpData rewrites upper<lower to 10000, so pass kCeiling directly.
//   * The lock must never be removed between passes: doing so opens a window in
//     which a hit lands unclamped, which is why the earlier remove+add replay
//     still let targets die while the real dumpling held them.
//   * No element instance is needed, and the element path is not used any more.
// Confirmed by hook (2026-12-31, dumplings eaten): the dumpling's lock is driven by
// LockHpElement.Execute, called ~117 times while the buff runs. BuffElement merely
// injects that element; SpecialElement is not involved (counter stayed at 0).
// So: drive the target's own LockHpElement every pass, exactly like the dumpling's
// element does, and keep the raw AddLockHpData only as a fallback.
void EnsureLock(Runtime& r, Object* data, Held& held, std::int32_t lower, bool total, bool force,
    Category category) {
    (void)total;
    (void)force;
    if (!data) return;
    auto* property = AlivePropertyOf(r, data);
    if (!property) return;
    // 1) Try the game's own LockHpElement if the target carries one. This is
    //    only a bonus: calling Execute() directly on an element that is not
    //    really running does nothing. Measured 04:56: 93640 (cfg 400070) had a
    //    LockHpElement, the old code then skipped the raw path, and
    //    lockTotal/rows stayed 0 (boss unprotected).
    bool driven = false;
    try {
        auto* elements = ElementPropertyOf(r, data);
        if (elements) {
            // The replicated dumpling buff injects its LockHpElement into
            // injectedElements, not existElements (measured 09:29: 600087 was
            // executing with attacker=execute=source=boss while the boss's
            // existElements list never contained 600087). Scan both.
            const auto scan = [&](const char* getter) -> bool {
                auto* list = r.Invoke(
                    r.Method(ClassOf(r, elements), getter, "@ref"), elements);
                bool any = false;
                for (auto* el : r.Items(list, 160)) {
                    try {
                        const auto name = r.View().TypeName(
                            r.Api().v1.il2cpp_class_get_type(ClassOf(r, el)));
                        if (name.find("LockHpElement") == std::string::npos) continue;
                        std::int32_t low = lower, high = kCeiling;
                        bool lock_total = true;
                        r.Invoke(r.Method(ClassOf(r, el), "SetLockPercent", "System.Void",
                            {kInt, kInt, "System.Boolean"}), el, {&low, &high, &lock_total});
                        r.Invoke(r.Method(ClassOf(r, el), "Execute", "System.Void"), el);
                        const auto cfg = *reinterpret_cast<const std::int32_t*>(
                            static_cast<const std::uint8_t*>(
                                static_cast<const void*>(el)) + 0xD8);
                        if (cfg == 600087 && !held.element) {
                            LogOnce((static_cast<std::uint64_t>(held.entity) << 8) | 7,
                                "buffInjected: entity=" + std::to_string(held.entity) +
                                " cfg=" + std::to_string(cfg) +
                                " element=" + std::to_string(
                                    r.Value<std::uint64_t>(r.Invoke(
                                        r.Method(ClassOf(r, el), "get_uniqueId",
                                        "System.UInt64"), el))));
                        }
                        any = true;
                    } catch (...) {}
                }
                return any;
            };
            // Both lists must be scanned every pass: existElements usually holds
            // this plugin's own LockHpElement (so an else-if would skip
            // injectedElements where the dumpling's 600087 lives).
            const bool exist_found = scan("get_existElements");
            const bool injected_found = scan("get_injectedElements");
            driven = exist_found || injected_found;
        }
    } catch (...) {}
    // 2) Raw lock always follows, verified against the property's own lock
    //    percent. Never remove-then-add: the pass runs every <=50 ms, so
    //    removing the lock first opens ~20 unclamped windows per second.
    //    "Already locked" means current >= lower (a larger percent is a
    //    stricter/higher floor). Measured 04:32:53: a game-applied 900 (9%)
    //    lock made the old inverted test add ~21 rows/s (rows=15780 by 04:47).
    bool raw_added = false;
    std::int32_t current{};
    try {
        current = Get<std::int32_t>(r, property, "lockTotalHpPercent", kInt);
    } catch (...) {}
    if (current < lower) {
        bool lock_total = true;
        auto low = lower;
        auto high = kCeiling;
        const auto id = r.Value<std::int32_t>(r.Invoke(
            r.Method(ClassOf(r, property), "AddLockHpData", kInt,
                {kInt, kInt, "System.Boolean"}),
            property, {&low, &high, &lock_total}));
        if (id > 0) held.lock = id;
        raw_added = true;
    }
    // Second, independent lock on the current HP bar. Measured 04:23:40:
    // with only the total lock, a two-bar boss went 1339 -> 298 (floor) -> 0,
    // i.e. the bar itself was never clamped. lockHpPercent is the per-bar
    // percentage, so request it explicitly.
    std::int32_t per_bar{};
    try {
        per_bar = Get<std::int32_t>(r, property, "lockHpPercent", kInt);
    } catch (...) {}
    if (per_bar < lower) {
        bool bar_total = false;
        auto bar_low = lower;
        auto bar_high = kCeiling;
        const auto bar_id = r.Value<std::int32_t>(r.Invoke(
            r.Method(ClassOf(r, property), "AddLockHpData", kInt,
                {kInt, kInt, "System.Boolean"}),
            property, {&bar_low, &bar_high, &bar_total}));
        if (bar_id > 0) held.lock_bar = bar_id;
        raw_added = true;
    }
    try {
        current = Get<std::int32_t>(r, property, "lockTotalHpPercent", kInt);
        per_bar = Get<std::int32_t>(r, property, "lockHpPercent", kInt);
    } catch (...) {}
    // Route B: create a REAL LockHpElement on the target through the game's own
    // public API. LockHpElement.LockHp(Int32, Int32, Int32, Boolean) is static
    // and its disassembly (0x19245D0) calls EntityManager.GetEntity with argument
    // 1 and ConfigManager.GetElement with the fixed common lock config, so it is
    // "create the lock element on this entity". Unlike writing the lock
    // dictionary by hand, this produces an element the game registers and syncs.
    // Arguments 2/3 follow the same order as SetLockPercent(low, high, total):
    // the low floor and the ceiling, in ten-thousandths.
    // The created element is not permanent: measured 07:37, LockHp produced
    // `LockHpElement ... dur=26.6 lock=100/10000/1`, it expired 26 s later and
    // the boss died ten seconds after that. So re-create it whenever the stored
    // uid is gone from the target's element list.
    // The element instance stays in the list after it expires, so "is it still
    // there" is not a usable signal (measured 07:38: no re-creation was logged).
    // Its lifetime is 26.6 s, so re-create it every 20 s: there is always a live
    // element covering the target.
    const auto element_now = Clock::now();
    bool need_lock_element = !driven && category == Category::Boss &&
        (force || held.element == 0 || held.element_retry == Clock::time_point{} ||
         element_now - held.element_retry > std::chrono::seconds(20));
    if (need_lock_element) {
        try {
            std::int32_t target_id = held.entity;
            std::int32_t lock_low = lower;
            std::int32_t lock_high = kCeiling;
            bool lock_total = true;
            const auto created = r.Value<std::uint64_t>(r.Invoke(
                r.Method("Lens.Gameplay.Modules.BigWorld.LockHpElement", "LockHp",
                    "System.UInt64", {kInt, kInt, kInt, "System.Boolean"}, true),
                nullptr, {&target_id, &lock_low, &lock_high, &lock_total}));
            if (created != 0) {
                held.element = created;
                held.element_retry = element_now;
                std::int32_t lock_now{-1}, bar_now{-1};
                try {
                    lock_now = Get<std::int32_t>(r, property, "lockTotalHpPercent", kInt);
                    bar_now = Get<std::int32_t>(r, property, "lockHpPercent", kInt);
                } catch (...) {}
                if (g_core && g_core->log) {
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView("lockHp: entity=" + std::to_string(held.entity) +
                            " uid=" + std::to_string(created) +
                            " low=" + std::to_string(lock_low) +
                            " force=" + std::to_string(force ? 1 : 0) +
                            " lockNow=" + std::to_string(lock_now) +
                            "/" + std::to_string(bar_now)));
                }
            }
        } catch (...) {}
    }
    LogOnce((static_cast<std::uint64_t>(held.entity) << 8) | 1,
        "lock applied: entity=" + std::to_string(held.entity) +
        " lower=" + std::to_string(lower) +
        " total=" + std::to_string(current) +
        " bar=" + std::to_string(per_bar) +
        (driven ? " via element" : "") + (raw_added ? " via raw" : ""));
}
// Releases both channels. OnReset_Internal is what the game itself calls when an
// element expires: it removes the element-owned lock id and clears its fields.
void ReleaseLock(Runtime& r, Object* data, Held& held) {
    if (held.element) {
        try {
            if (auto* element = FindElement(r, data, held.element))
                r.Invoke(r.Method(ClassOf(r, element), "OnReset_Internal", "System.Void"), element);
        } catch (...) {}
    }
    if (auto* property = AlivePropertyOf(r, data)) {
        for (const auto id : {held.element_lock, held.lock, held.lock_bar}) {
            if (id <= 0) continue;
            try { RemoveLock(r, property, id); } catch (...) {}
        }
    }
    held = {};
}

// ---------------------------------------------------------------------------
// Death suppression (locked targets only)
// Measured 2026-12-31: a world boss dies through the LOCAL
// AliveStateNetwork.Dead call (local=1 remote=0), not RemoteEntityDead.
// Blocking that call for a locked target keeps it alive; every other entity is
// passed through so the rest of the game behaves normally.
// ---------------------------------------------------------------------------
const CabbirdHookServiceV1* g_hook{};
const CabbirdUnityMetadataServiceV1* g_meta{};
std::uintptr_t g_dead_orig{};
CabbirdGenerationHandleV1 g_dead_handle{};
std::atomic_bool g_hook_installed{};
std::mutex g_guard_mutex;
std::set<std::uintptr_t> g_guard_networks;
std::map<std::uintptr_t, std::int32_t> g_guard_entities;

bool IsGuarded(std::uintptr_t network) {
    if (!network) return false;
    std::scoped_lock guard(g_guard_mutex);
    return g_guard_networks.count(network) != 0;
}
std::atomic<std::uintptr_t> g_last_dead_self{};
std::atomic<std::uint16_t> g_recent_recv_ids[8]{};
std::atomic<int> g_last_dead_hit{-1};
std::atomic<std::uint32_t> g_dead_total{};
std::atomic<std::uint32_t> g_guard_count{};
std::uintptr_t g_main_orig{};
CabbirdGenerationHandleV1 g_main_handle{};
std::atomic<std::uint32_t> g_main_calls{};
std::atomic<int> g_main_hit{-1};
std::uintptr_t g_remote_orig{}, g_check_orig{}, g_status_orig{};
CabbirdGenerationHandleV1 g_remote_handle{}, g_check_handle{}, g_status_handle{};
std::atomic<std::uint32_t> g_remote_calls{}, g_check_calls{}, g_status_calls{};
std::atomic<int> g_status_hit{-1};
std::uintptr_t g_emdead_orig{};
CabbirdGenerationHandleV1 g_emdead_handle{};
std::atomic<std::uint32_t> g_emdead_calls{};
std::atomic<std::int32_t> g_emdead_last{-1};
// EntityManager.OnEntityDead(Int32, Boolean) is the game's own death notification
// (GlobalExtermination already hooks it for kill counting).
bool IsGuardedBossId(std::int32_t id);
void __fastcall EmDeadDetour(std::int32_t id, bool fromServer, void* method) noexcept {
    g_emdead_calls.fetch_add(1, std::memory_order_relaxed);
    g_emdead_last.store(id, std::memory_order_relaxed);
    try {
        if (IsGuardedBossId(id)) {
            if (g_core && g_core->log) {
                const auto message = "boss OnEntityDead: entity=" + std::to_string(id) +
                    " fromServer=" + std::to_string(fromServer ? 1 : 0);
                g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    StringView(message));
            }
        }
    } catch (...) {}
    if (g_emdead_orig)
        reinterpret_cast<void(__fastcall*)(std::int32_t, bool, void*)>(g_emdead_orig)(
            id, fromServer, method);
}
// ---------------------------------------------------------------------------
// Network layer. DamageRecord / EntityHandle are reference types, so hooking
// DamageService.AddDamageData(DamageRecord, EntityHandle, Boolean) is a
// pointer-only ABI -- unlike AliveElementSystem.InjectElement, which passes two
// large value types by value and crashed when forwarded.
//
// DamageRecord.IsLockBlood (offset 0x68) is copied into HurtInfo.hpLocked by
// DamageService.ParseInfo (disassembled: ParseInfo+0x323 does
// `movzx edx,[rdi+0x68]; call set_hpLocked`). That flag is what the server
// reads to decide whether a target may die. Local HP clamping alone was not
// enough: the server still removed the boss, so the flag is what we set.
// ---------------------------------------------------------------------------
constexpr std::size_t kMaxGuardedEntities = 64;
// Per locked target we cache the current bar HP and the absolute floor (1% of
// maxHp). The damage hook uses them to decide whether a record would be lethal
// without depending on DamageRecord.hpBefore/hpAfter, which may not be filled in
// yet when AddDamageData runs.
struct GuardedTarget {
    std::atomic<std::uintptr_t> entity{};
    std::atomic<std::uintptr_t> property{};
    std::atomic<float> hp{0.0f};
    std::atomic<float> floor{0.0f};
    std::atomic<std::uint32_t> tick{0};
    std::atomic<std::int32_t> id{};
    std::atomic<std::int32_t> category{};
    // Estimated SERVER hp. Every damage record that reaches the server goes
    // through GuardRecord, so serverHp = initial - sum(reported) is exact as
    // long as the initial value is right. That is what lets the boss drop to the
    // 1% floor and stop there instead of being tanked outright.
    std::atomic<float> est{0.0f};
    std::atomic<std::int32_t> bar{-1};
    // Per-fight verification, printed once when the boss leaves the world.
    // Exists so testing a new boss costs one log line instead of a manual log
    // dig: cfg says which boss, minHp/floorTicks say whether the floor held.
    std::atomic<std::int32_t> cfg{-1};
    std::atomic<float> min_hp{-1.0f};
    std::atomic<std::uint32_t> floor_ticks{0};
    // Current-bar HP and floor, refreshed by every lock pass. The outgoing
    // HurtInfo only carries a handle id, and that id is not the entity id, so
    // AddHurtDetour identifies the target by matching (curHp - hpChange)
    // against these two values instead of decoding the handle.
    std::atomic<float> bar_hp{0.0f};
    std::atomic<float> bar_floor{0.0f};
};
GuardedTarget g_guarded_entities[kMaxGuardedEntities]{};
std::atomic<std::uint32_t> g_guarded_cursor{};
// Incremented once per lock pass. Entries that stop being refreshed (target
// died, slot reused by the allocator) go stale and are ignored by the damage
// hook instead of freezing an unrelated entity.
std::atomic<std::uint32_t> g_pass_tick{};
// Function-local statics with non-trivial destructors trigger
// "unsupported-static-tls" in this loader (measured 08:50:41, the whole plugin
// reload was rolled back). Keep these at namespace scope instead.
std::mutex g_boss_hp_log_mutex;
std::map<std::int32_t, Clock::time_point> g_boss_hp_log;

GuardedTarget* FindGuarded(std::uintptr_t entity) {
    if (!entity) return nullptr;
    for (auto& slot : g_guarded_entities)
        if (slot.entity.load(std::memory_order_relaxed) == entity) return &slot;
    return nullptr;
}
GuardedTarget* FindGuardedById(std::int32_t id) {
    if (id <= 0) return nullptr;
    for (auto& slot : g_guarded_entities)
        if (slot.id.load(std::memory_order_relaxed) == id) return &slot;
    return nullptr;
}
bool IsGuardedBossId(std::int32_t id) {
    auto* slot = FindGuardedById(id);
    return slot != nullptr &&
        slot->category.load(std::memory_order_relaxed) ==
            static_cast<std::int32_t>(Category::Boss);
}
bool IsGuardedEntity(std::uintptr_t entity) {
    return FindGuarded(entity) != nullptr;
}
// AliveEntity's own id. AliveEntity.data (AliveData) sits at 0x130 and
// BaseData.entityId (get_entityId) at 0x130 inside it, so the id is two hops
// away. Needed because AliveEntity.OnDead/OnDying receive the AliveEntity
// object, while the guarded table stores ids -- pointer equality never matched
// there (measured 10:13:16: onDead=240 onDeadBlocked=0 while the boss died).
std::int32_t AliveEntityId(void* self) {
    if (self == nullptr) return 0;
    const auto data = *reinterpret_cast<const std::uintptr_t*>(
        static_cast<const std::uint8_t*>(self) + 0x130);
    if (data < 0x10000) return 0;
    const auto id = *reinterpret_cast<const std::int32_t*>(
        reinterpret_cast<const std::uint8_t*>(data) + 0x130);
    if (id <= 0 || id > 100000000) return 0;
    return id;
}
bool IsGuardedBossSelf(void* self) {
    if (self == nullptr) return false;
    try {
        if (IsGuardedEntity(reinterpret_cast<std::uintptr_t>(self))) return true;
        const auto id = AliveEntityId(self);
        return id > 0 && IsGuardedBossId(id);
    } catch (...) {}
    return false;
}
// The floor has to use the SAME basis as the game's own lock. Measured
// 06:04:40 on 400062: the local lock stopped at 194, which is
// totalMaxHp(19368) x 1%, not maxHp(7043) x 1% (=70). Using the per-bar maximum
// made this plugin keep reporting damage after the client had already stopped,
// so the server drained to 0 and killed the boss. Everything below is therefore
// expressed in TOTAL hp.
void UpdateGuardedHp(std::uintptr_t entity, std::uintptr_t property, float total_hp,
    float floor, float max_total_hp, std::int32_t bar) {
    if (auto* slot = FindGuarded(entity)) {
        slot->property.store(property, std::memory_order_relaxed);
        slot->hp.store(total_hp, std::memory_order_relaxed);
        slot->floor.store(floor, std::memory_order_relaxed);
        // A new HP bar (or a reset) can only raise the estimate; otherwise the
        // running estimate from the reported damage stream keeps it exact.
        const auto previous_bar = slot->bar.exchange(bar, std::memory_order_relaxed);
        if (previous_bar < 0) {
            // First sighting: trust the live total (the boss may already be hurt).
            slot->est.store(total_hp, std::memory_order_relaxed);
        } else if (previous_bar != bar) {
            // A new bar arrives with its own remaining total (measured 06:04:34:
            // bar 0 ended at 2557, bar 1 started at 12325 and TotalHp read 12325,
            // not the full 19368), so take the live value.
            slot->est.store(total_hp, std::memory_order_relaxed);
        } else {
            const auto estimate = slot->est.load(std::memory_order_relaxed);
            if (estimate <= 0.0f || total_hp > estimate) {
                slot->est.store(total_hp, std::memory_order_relaxed);
            } else if (total_hp + 1.0f < estimate) {
                // The client lost more HP than this plugin reported, so some
                // damage bypassed GuardRecord. Trust the live total and resync,
                // otherwise the estimate stays too high and keeps letting
                // damage through.
                slot->est.store(total_hp, std::memory_order_relaxed);
            }
        }
        slot->tick.store(g_pass_tick.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
    }
}
GuardedTarget* FindGuardedByProperty(std::uintptr_t property) {
    if (!property) return nullptr;
    for (auto& slot : g_guarded_entities)
        if (slot.property.load(std::memory_order_relaxed) == property) return &slot;
    return nullptr;
}
void RegisterGuardedEntity(std::uintptr_t entity, std::int32_t id, std::int32_t category) {
    if (!entity) return;
    for (auto& slot : g_guarded_entities) {
        const auto current = slot.entity.load(std::memory_order_relaxed);
        if (current == entity) {
            slot.id.store(id, std::memory_order_relaxed);
            slot.category.store(category, std::memory_order_relaxed);
            return;
        }
        if (current == 0) {
            std::uintptr_t empty{};
            if (slot.entity.compare_exchange_strong(empty, entity, std::memory_order_relaxed)) {
                slot.id.store(id, std::memory_order_relaxed);
                slot.category.store(category, std::memory_order_relaxed);
                return;
            }
        }
    }
    // Table full: replace round-robin. Stale slots are harmless because every
    // live target re-registers on each lock pass.
    auto& slot = g_guarded_entities[g_guarded_cursor.fetch_add(
        1, std::memory_order_relaxed) % kMaxGuardedEntities];
    slot.hp.store(0.0f, std::memory_order_relaxed);
    slot.floor.store(0.0f, std::memory_order_relaxed);
    slot.id.store(id, std::memory_order_relaxed);
    slot.category.store(category, std::memory_order_relaxed);
    slot.entity.store(entity, std::memory_order_relaxed);
}

std::uintptr_t g_dmg_orig{};
CabbirdGenerationHandleV1 g_dmg_handle{};
std::atomic<std::uint32_t> g_dmg_calls{}, g_dmg_guarded{}, g_dmg_flagged{}, g_dmg_nonzero{},
    g_dmg_cancelled{}, g_dmg_zeroed{};
std::atomic<std::int32_t> g_dmg_lock{-1}, g_dmg_expect{}, g_dmg_real{};
std::atomic<std::int32_t> g_dmg_min{0}, g_dmg_max{0};

void GuardRecord(void* record) {
    try {
        auto* raw = static_cast<std::uint8_t*>(record);
        if (raw != nullptr) {
            // 0x60 TargetEntity (EntityHandle), 0x10 its Entity.
            const auto target = *reinterpret_cast<const std::uintptr_t*>(raw + 0x60);
            std::uintptr_t entity{};
            if (target) entity = *reinterpret_cast<const std::uintptr_t*>(target + 0x10);
            auto* slot = FindGuarded(entity);
            if (slot != nullptr &&
                g_pass_tick.load(std::memory_order_relaxed) -
                    slot->tick.load(std::memory_order_relaxed) > 40)
                slot = nullptr; // stale: target no longer refreshed by a lock pass
            // Record which category the player is actually hitting. The buff is
            // driven by this, not by "a boss exists in AOI".
            {
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now().time_since_epoch()).count();
                if (slot != nullptr)
                    g_last_hit_enabled_ms.store(now_ms, std::memory_order_relaxed);
                else if (entity != 0)
                    g_last_hit_disabled_ms.store(now_ms, std::memory_order_relaxed);
            }
            // Per-category protection: the injected buff is global, so any hit on
            // a target whose category is NOT enabled must have its lock element
            // (600087) removed. The id is queued here and released by the next
            // lock pass, which is the only place with a Runtime handle.
            if (slot == nullptr && entity != 0) {
                std::int32_t target_id = 0;
                try {
                    const auto data = *reinterpret_cast<const std::uintptr_t*>(
                        reinterpret_cast<const std::uint8_t*>(entity) + 0x18);
                    if (data > 0x10000) {
                        target_id = *reinterpret_cast<const std::int32_t*>(
                            reinterpret_cast<const std::uint8_t*>(data) + 0x130);
                    }
                } catch (...) {}
                if (target_id > 0 && target_id < 100000000)
                    QueueLockRelease(target_id);
            }
            if (slot != nullptr) {
                g_dmg_guarded.fetch_add(1, std::memory_order_relaxed);
                g_dmg_lock.store(raw[0x68], std::memory_order_relaxed);
                auto* expect = reinterpret_cast<std::int32_t*>(raw + 0x70);
                auto* real = reinterpret_cast<std::int32_t*>(raw + 0x6C);
                auto* hp_before = reinterpret_cast<float*>(raw + 0xB8);
                auto* hp_after = reinterpret_cast<float*>(raw + 0xBC);
                const auto before = *expect;
                g_dmg_expect.store(before, std::memory_order_relaxed);
                g_dmg_real.store(*real, std::memory_order_relaxed);
                if (before != 0) {
                    g_dmg_nonzero.fetch_add(1, std::memory_order_relaxed);
                    // Track the signed range so a probe can tell clamped
                    // (0) from damage that really went out.
                    auto low = g_dmg_min.load(std::memory_order_relaxed);
                    while (before < low &&
                           !g_dmg_min.compare_exchange_weak(low, before,
                               std::memory_order_relaxed)) {}
                    auto high = g_dmg_max.load(std::memory_order_relaxed);
                    while (before > high &&
                           !g_dmg_max.compare_exchange_weak(high, before,
                               std::memory_order_relaxed)) {}
                }
                if (raw[0x68] == 0) {
                    raw[0x68] = 1;
                    g_dmg_flagged.fetch_add(1, std::memory_order_relaxed);
                }
                // Packet-level floor. The client clamp can be bypassed by a hit
                // that lands while the lock dictionary has no row (or when the
                // boss swaps its HP bar on phase change). Clamp the reported
                // change here -- before it is serialised into HurtInfo -- so the
                // server never receives a lethal amount.
                //
                // Two independent signals: the record's own hpBefore/hpAfter
                // (may still be zero at this point) and the HP/floor this plugin
                // cached during the last lock pass.
                const auto known_hp = slot->hp.load(std::memory_order_relaxed);
                const auto floor_hp = slot->floor.load(std::memory_order_relaxed);
                // Bosses are settled by the server: measured 05:50:09,
                // "boss OnEntityDead: entity=90086 fromServer=1" while 80 damage
                // records had been reported and only 2 were clamped. So the
                // reported stream itself has to respect the floor: report only
                // as much damage as the server's remaining HP can absorb above
                // 1%. The server's HP equals initial - sum(reported) because
                // every record passes through here, so a running estimate is
                // exact. Result: the bar drops to 1% and stops, never to 0.
                if (slot->category.load(std::memory_order_relaxed) ==
                    static_cast<std::int32_t>(Category::Boss)) {
                    float floor_hp = slot->floor.load(std::memory_order_relaxed);
                    auto room_hp = slot->est.load(std::memory_order_relaxed);
                    if (room_hp <= 0.0f) {
                        // No estimate yet: be conservative and report nothing.
                        *expect = 0;
                        *real = 0;
                        *reinterpret_cast<float*>(raw + 0x18) = 0.0f;
                        if (before != 0) {
                            g_dmg_cancelled.fetch_add(1, std::memory_order_relaxed);
                            g_dmg_zeroed.fetch_add(1, std::memory_order_relaxed);
                        }
                        return;
                    }
                    std::int32_t allowed{};
                    if (before < 0 && room_hp > floor_hp) {
                        const auto want = static_cast<float>(-before);
                        const auto room = room_hp - floor_hp;
                        const auto take = want < room ? want : room;
                        allowed = static_cast<std::int32_t>(take);
                        if (allowed > -before) allowed = -before;
                    }
                    auto next = room_hp - static_cast<float>(allowed);
                    if (next < floor_hp) next = floor_hp;
                    slot->est.store(next, std::memory_order_relaxed);
                    if (allowed != before) {
                        g_dmg_cancelled.fetch_add(1, std::memory_order_relaxed);
                        if (allowed == 0) {
                            g_dmg_zeroed.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    *expect = -allowed;
                    *real = 0;
                    *hp_after = next;
                    // DamageRecord.damage (0x18, Single) is the PRIMARY value of
                    // the record; ExpectedHpChange/RealDamage are derived from
                    // it. Measured 12:01:11 on 310054: cancelled == nonzero
                    // (336/336) -- every record had already been zeroed here --
                    // yet the bar kept dropping and the boss died 96 ms after
                    // reaching the floor. Writing only the derived fields was
                    // cosmetic. Clamp the primary field too.
                    *reinterpret_cast<float*>(raw + 0x18) =
                        static_cast<float>(allowed);
                    if (raw[0x68] == 0) raw[0x68] = 1;
                    return;
                }
                std::int32_t allowed = before;
                bool lethal = false;
                if (*hp_before > 0.0f && *hp_after <= 0.0f) {
                    lethal = true;
                    allowed = 0;
                    *hp_after = *hp_before;
                } else if (before < 0 && known_hp > 0.0f && floor_hp > 0.0f &&
                           known_hp + static_cast<float>(before) < floor_hp) {
                    lethal = true;
                    const auto room = floor_hp - known_hp;
                    allowed = room > 0.0f ? static_cast<std::int32_t>(room) : 0;
                    *hp_after = known_hp + static_cast<float>(allowed);
                }
                if (lethal) {
                    *expect = allowed;
                    *real = 0;
                    // Also clamp the primary damage field (0x18), see the boss
                    // branch: the derived fields alone do not stop the bar.
                    *reinterpret_cast<float*>(raw + 0x18) =
                        static_cast<float>(allowed);
                    g_dmg_cancelled.fetch_add(1, std::memory_order_relaxed);
                }
                // Advance the projection so the next record in the same batch is
                // judged against the post-hit HP instead of the value cached by
                // the last lock pass (<=50 ms old). Without this, consecutive
                // small hits each looked non-lethal and the bar reached 0 --
                // measured 04:23:40, cancelled only 2 out of 30 damage records.
                if (known_hp > 0.0f) {
                    auto projected = known_hp + static_cast<float>(lethal ? allowed : before);
                    if (projected < 0.0f) projected = 0.0f;
                    slot->hp.store(projected, std::memory_order_relaxed);
                }
            }
        }
    } catch (...) {}
}
void __fastcall DamageDetour(void* self, void* record, void* handle, bool sync,
    void* method) noexcept {
    g_dmg_calls.fetch_add(1, std::memory_order_relaxed);
    GuardRecord(record);
    if (g_dmg_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*, bool, void*)>(g_dmg_orig)(
            self, record, handle, sync, method);
}
// DamageService.SyncHurt(DamageRecord, EntityHandle, Boolean) is static and
// takes only reference types + a bool, so it is as safe to hook as
// AddDamageData but runs earlier in the damage pipeline. Cancelling a lethal
// hit here stops the HP write that a one-shot relies on.
std::uintptr_t g_synchurt_orig{};
CabbirdGenerationHandleV1 g_synchurt_handle{};
std::atomic<std::uint32_t> g_synchurt_calls{};
void __fastcall SyncHurtDetour(void* record, void* handle, bool flag,
    void* method) noexcept {
    g_synchurt_calls.fetch_add(1, std::memory_order_relaxed);
    GuardRecord(record);
    if (g_synchurt_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, bool, void*)>(g_synchurt_orig)(
            record, handle, flag, method);
}
// ---------------------------------------------------------------------------
// Entity removal. Measured 04:26: a world boss was removed with FULL HP
// (hp=14876/14876) and without a single AliveStateNetwork.Dead call, so it was
// never "killed" on the client -- it was taken out of the entity manager.
// EntityManager exposes an explicit removal chain that takes an Int32 id, so
// blocking it for a guarded boss is the last client-side gate.
// ---------------------------------------------------------------------------
std::uintptr_t g_remove_orig{}, g_remove_now_orig{};
CabbirdGenerationHandleV1 g_remove_handle{}, g_remove_now_handle{};
std::atomic<std::uint32_t> g_remove_calls{}, g_remove_blocked{};
std::atomic<std::int32_t> g_remove_last{-1};

// Inbound message ids. Blocking a local removal only leaves a zombie: the game
// settles the kill anyway (measured 05:19, removeBlocked=8 while the boss still
// counted as killed). A server-driven death therefore has to be caught on the
// inbound side, and the first step is knowing which message ids exist.
std::uintptr_t g_recv_orig{};
CabbirdGenerationHandleV1 g_recv_handle{};
std::atomic<std::uint32_t> g_recv_calls{};
std::atomic<std::uint16_t> g_recv_last{};
constexpr std::size_t kMaxSeenMsgIds = 48;
std::atomic<std::uint16_t> g_seen_msg_ids[kMaxSeenMsgIds]{};
std::atomic<std::uint32_t> g_seen_cursor{};

void NoteMsgId(std::uint16_t id) {
    // Ring of the most recent inbound ids, so a batch death can be tied to the
    // packet that caused it (recvLast only holds the last one and is usually a
    // high-frequency id, measured 12:21 = 17662 for the whole fight).
    {
        static std::atomic<std::uint32_t> cursor{};
        g_recent_recv_ids[cursor.fetch_add(1, std::memory_order_relaxed) % 8].store(
            id, std::memory_order_relaxed);
    }
    for (auto& slot : g_seen_msg_ids) {
        const auto current = slot.load(std::memory_order_relaxed);
        if (current == id) return;
        if (current == 0) {
            std::uint16_t empty{};
            if (slot.compare_exchange_strong(empty, id, std::memory_order_relaxed)) {
                LogOnce(0x4000u + id, "recv msgId=" + std::to_string(id));
                return;
            }
        }
    }
    auto& slot = g_seen_msg_ids[g_seen_cursor.fetch_add(1, std::memory_order_relaxed) %
        kMaxSeenMsgIds];
    slot.store(id, std::memory_order_relaxed);
    LogOnce(0x4000u + id, "recv msgId=" + std::to_string(id));
}
// MainChannel.OnReceiveMsg(INetMsg): ABI is (self=rcx, message=rdx, method=r8).
// Outbound side of the same channel, plus the two BattleService entry points
// that carry HurtInfo to the wire. All are reference/scalar signatures taken
// from cabbird.unity.dump:
//   MainChannel.Send(INetMsg)
//   BattleService.AddHurtInfo(Protocal.Cs.HurtInfo)      static, 1 ref
//   BattleService.SendBattleInfoDatas(Boolean)           static, 1 bool
std::uintptr_t g_send_orig{};
CabbirdGenerationHandleV1 g_send_handle{};
std::atomic<std::uint32_t> g_send_calls{};
std::atomic<std::uint16_t> g_send_last{};
constexpr std::size_t kMaxSentMsgIds = 48;
std::atomic<std::uint16_t> g_sent_msg_ids[kMaxSentMsgIds]{};
std::atomic<std::uint32_t> g_sent_cursor{};

void NoteSentMsgId(std::uint16_t id) {
    for (auto& slot : g_sent_msg_ids) {
        const auto current = slot.load(std::memory_order_relaxed);
        if (current == id) return;
        if (current == 0) {
            std::uint16_t empty{};
            if (slot.compare_exchange_strong(empty, id, std::memory_order_relaxed)) {
                LogOnce(0x8000u + id, "send msgId=" + std::to_string(id));
                return;
            }
        }
    }
    g_sent_msg_ids[g_sent_cursor.fetch_add(1, std::memory_order_relaxed) % kMaxSentMsgIds]
        .store(id, std::memory_order_relaxed);
    LogOnce(0x8000u + id, "send msgId=" + std::to_string(id));
}
void __fastcall SendDetour(void* self, void* message, void* method) noexcept {
    g_send_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        if (message) {
            std::uint16_t id{};
            std::memcpy(&id, reinterpret_cast<const void*>(
                reinterpret_cast<std::uintptr_t>(message) + 2), sizeof(id));
            g_send_last.store(id, std::memory_order_relaxed);
            NoteSentMsgId(id);
        }
    } catch (...) {}
    if (g_send_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*)>(g_send_orig)(
            self, message, method);
}
std::uintptr_t g_addhurt_orig{};
CabbirdGenerationHandleV1 g_addhurt_handle{};
std::atomic<std::uint32_t> g_addhurt_calls{};
std::atomic<std::int64_t> g_addhurt_tar{};
std::atomic<std::int32_t> g_addhurt_hp{};
std::atomic<std::int32_t> g_addhurt_cur{};
// Measured 11:45:23 on 310054 (雷冠牦): the bar sat exactly on the 9 % floor
// (30719/341324) and never sampled below it, yet triggerDead arrived 8 s later.
// A2 rewrites HP back to the floor after every hit, so the local samples hide
// the lethal one. What is NOT clamped is the hurt change sent to the server
// (HurtInfo.hpChange @0x4C). These two counters surface the largest outgoing
// change so that killed blow can be identified and then clamped.
std::atomic<std::int32_t> g_addhurt_biggest{};
std::atomic<std::uint32_t> g_addhurt_big_logged{};
// HurtInfo layout (dump): tarId Nullable<UInt64> @0x30 (value @0x38),
// hpChange Nullable<Int32> @0x48 (value @0x4C), curHp Nullable<UInt32> @0x50
// (value @0x54).
void __fastcall AddHurtDetour(void* info, void* method) noexcept {
    g_addhurt_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        auto* raw = static_cast<std::uint8_t*>(info);
        if (raw != nullptr) {
            if (raw[0x30] != 0) {
                std::uint64_t tar{};
                std::memcpy(&tar, raw + 0x38, sizeof(tar));
                g_addhurt_tar.store(static_cast<std::int64_t>(tar),
                    std::memory_order_relaxed);
            }
            if (raw[0x48] != 0) {
                std::int32_t change{};
                std::memcpy(&change, raw + 0x4C, sizeof(change));
                g_addhurt_hp.store(change, std::memory_order_relaxed);
                const auto magnitude = change < 0 ? -change : change;
                if (magnitude > g_addhurt_biggest.load(std::memory_order_relaxed) &&
                    g_addhurt_big_logged.fetch_add(1, std::memory_order_relaxed) < 20 &&
                    g_core && g_core->log) {
                    g_addhurt_biggest.store(magnitude, std::memory_order_relaxed);
                    std::uint64_t tar{};
                    if (raw[0x30] != 0) std::memcpy(&tar, raw + 0x38, sizeof(tar));
                    std::uint32_t cur{};
                    if (raw[0x50] != 0) std::memcpy(&cur, raw + 0x54, sizeof(cur));
                    const auto msg = "addHurt BIG: tar=" + std::to_string(tar) +
                        " change=" + std::to_string(change) +
                        " cur=" + std::to_string(cur);
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(msg));
                }
            }
            if (raw[0x50] != 0) {
                std::uint32_t cur{};
                std::memcpy(&cur, raw + 0x54, sizeof(cur));
                g_addhurt_cur.store(static_cast<std::int32_t>(cur),
                    std::memory_order_relaxed);
                // ---- Damage immunity for a guarded boss ----------------------
                // This is the record that actually reaches the server; the
                // local DamageRecord clamp (GuardRecord) does not touch it.
                // Measured 11:45:23 on 310054: the bar sat on its 9 % floor and
                // still died, because one hit larger than the remaining HP was
                // reported verbatim.
                //
                // Identify the target by arithmetic instead of decoding the
                // handle: before = cur - change, and for a guarded boss that
                // value equals the current-bar HP this plugin just sampled.
                if (raw[0x48] != 0) {
                    std::int32_t change{};
                    std::memcpy(&change, raw + 0x4C, sizeof(change));
                    if (change < 0) {
                        const auto before =
                            static_cast<float>(static_cast<std::int64_t>(cur) - change);
                        for (auto& slot : g_guarded_entities) {
                            if (slot.category.load(std::memory_order_relaxed) !=
                                static_cast<std::int32_t>(Category::Boss))
                                continue;
                            const auto tracked_hp = slot.bar_hp.load(std::memory_order_relaxed);
                            const auto floor_hp = slot.bar_floor.load(std::memory_order_relaxed);
                            if (tracked_hp <= 0.0f || floor_hp <= 0.0f) continue;
                            const auto tolerance = (std::max)(2.0f, tracked_hp * 0.002f);
                            if (before < tracked_hp - tolerance ||
                                before > tracked_hp + tolerance)
                                continue;
                            // The hit landed on this boss: cap it at the floor.
                            const auto damage = static_cast<float>(-change);
                            const auto room = tracked_hp - floor_hp;
                            const auto allowed = room > 0.0f ? (std::min)(damage, room) : 0.0f;
                            if (allowed >= damage) {
                                // Nothing to clamp, but keep the tracked HP in
                                // step so the next record of the same burst
                                // still matches (lock passes are 0.5 s apart,
                                // a burst can carry several hits).
                                slot.bar_hp.store(static_cast<float>(cur),
                                    std::memory_order_relaxed);
                                break;
                            }
                            const auto clamped_change = -static_cast<std::int32_t>(allowed);
                            const auto clamped_cur = static_cast<std::uint32_t>(
                                before - allowed);
                            std::memcpy(raw + 0x4C, &clamped_change, sizeof(clamped_change));
                            std::memcpy(raw + 0x54, &clamped_cur, sizeof(clamped_cur));
                            slot.bar_hp.store(static_cast<float>(clamped_cur),
                                std::memory_order_relaxed);
                            g_dmg_cancelled.fetch_add(1, std::memory_order_relaxed);
                            LogOnce((static_cast<std::uint64_t>(
                                        slot.id.load(std::memory_order_relaxed)) << 8) | 13,
                                "hurtClamped: entity=" + std::to_string(
                                    slot.id.load(std::memory_order_relaxed)) +
                                    " damage=" + std::to_string(static_cast<int>(damage)) +
                                    " allowed=" + std::to_string(static_cast<int>(allowed)) +
                                    " floor=" + std::to_string(static_cast<int>(floor_hp)));
                            break;
                        }
                    }
                }
            }
        }
    } catch (...) {}
    if (g_addhurt_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_addhurt_orig)(info, method);
}
std::uintptr_t g_sendbi_orig{};
CabbirdGenerationHandleV1 g_sendbi_handle{};
std::atomic<std::uint32_t> g_sendbi_calls{};
// HitNetwork.OnServerDamageInfoSync(Protocal.Cs.SCDamageInfo): the server's own
// damage notification. SCDamageInfo layout (dump): fromId Nullable<UInt64> @0x20,
// tarId @0x30 (value @0x38), val @0x40 (value @0x44), tarHp @0x48 (value @0x4C).
// This is what tells us whether the server is using the numbers we reported or
// computing its own: measured 06:09, the client still showed 1110 HP (5.7%) when
// the boss was declared dead at 06:09:44.
std::uintptr_t g_srvhurt_orig{};
CabbirdGenerationHandleV1 g_srvhurt_handle{};
std::atomic<std::uint32_t> g_srvhurt_calls{};
std::atomic<std::int64_t> g_srvhurt_tar{};
std::atomic<std::int32_t> g_srvhurt_val{};
std::atomic<std::int32_t> g_srvhurt_hp{};
std::atomic<std::int32_t> g_srvhurt_min_hp{-1};
void __fastcall ServerHurtDetour(void* self, void* info, void* method) noexcept {
    g_srvhurt_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        auto* raw = static_cast<std::uint8_t*>(info);
        if (raw != nullptr) {
            if (raw[0x30] != 0) {
                std::uint64_t tar{};
                std::memcpy(&tar, raw + 0x38, sizeof(tar));
                g_srvhurt_tar.store(static_cast<std::int64_t>(tar),
                    std::memory_order_relaxed);
            }
            if (raw[0x40] != 0) {
                std::uint32_t val{};
                std::memcpy(&val, raw + 0x44, sizeof(val));
                g_srvhurt_val.store(static_cast<std::int32_t>(val),
                    std::memory_order_relaxed);
            }
            if (raw[0x48] != 0) {
                std::uint32_t hp{};
                std::memcpy(&hp, raw + 0x4C, sizeof(hp));
                const auto signed_hp = static_cast<std::int32_t>(hp);
                g_srvhurt_hp.store(signed_hp, std::memory_order_relaxed);
                const auto low = g_srvhurt_min_hp.load(std::memory_order_relaxed);
                if (low < 0 || signed_hp < low)
                    g_srvhurt_min_hp.store(signed_hp, std::memory_order_relaxed);
            }
        }
    } catch (...) {}
    if (g_srvhurt_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*)>(g_srvhurt_orig)(
            self, info, method);
}
// BattleService.AddBuffInfo(BufChgInfo): the queue where element/buff changes are
// reported to the server. BufChgInfo layout (dump): op Nullable<BuffOperator> @0x20,
// tarId Nullable<UInt64> @0x28 (value @0x30), buff ref @0x38, uniqueId @0x48
// (value @0x50). If the dumpling's lock reaches the server at all, it does so here.
std::uintptr_t g_addbuff_orig{};
CabbirdGenerationHandleV1 g_addbuff_handle{};
std::atomic<std::uint32_t> g_addbuff_calls{};
std::atomic<std::int64_t> g_addbuff_tar{};
std::atomic<std::int32_t> g_addbuff_op{-1};
std::atomic<std::int64_t> g_addbuff_unique{};
// AliveElementSystem.InjectElement -- the only public element-creation entry.
//
// Signature (cabbird.unity.dump):
//   InjectElement(Int32, Int32, Int32, Int32, AddElementStruct,
//                 CustomBattleVerifyInfo, List<AttributeEntry>, Int32,
//                 List<BattleLinkNode>, Int32, UInt64, Int32)
//
// Disassembly of 0x12D8600 confirms the calling convention: ecx/edx/r8d/r9d hold
// the four Int32s, then [rsp+0x140] is a POINTER to the AddElementStruct copy and
// [rsp+0x148] a pointer to the CustomBattleVerifyInfo copy (both large value
// types are passed by hidden pointer, MSVC x64 rules). Declaring all twelve
// parameters here reproduces that exact stack layout, which is what the earlier
// 5-parameter detour got wrong and crashed on.
std::uintptr_t g_inject_orig{};
CabbirdGenerationHandleV1 g_inject_handle{};
std::atomic<std::uint32_t> g_inject_calls{};
std::atomic<std::int32_t> g_inject_a{}, g_inject_b{}, g_inject_c{}, g_inject_d{};
std::atomic<std::int64_t> g_inject_g{};
// Bytes of the two value types exactly as the game passed them. Measured 07:05:
// the dumpling calls InjectElement(300000, 0, target, target, ...), so replaying
// these bytes is a faithful copy instead of a guess.
constexpr std::size_t kElementStructBytes = 0x88;
constexpr std::size_t kVerifyStructBytes = 0x38;
std::atomic_bool g_captured{};
std::uint8_t g_captured_element[kElementStructBytes]{};
std::uint8_t g_captured_verify[kVerifyStructBytes]{};
// The capture lives in this DLL's memory, so a hot reload would lose it. Persist
// it next to the game executable so a single dumpling is enough forever.
std::atomic_bool g_capture_saved{};
bool CapturePath(char (&out)[MAX_PATH]) {
    try {
        char exe[MAX_PATH]{};
        if (GetModuleFileNameA(nullptr, exe, MAX_PATH) == 0) return false;
        char* slash = std::strrchr(exe, '\\');
        if (!slash) return false;
        *slash = '\0';
        std::snprintf(out, sizeof(out), "%s\\KeepOneHp-capture.bin", exe);
        return true;
    } catch (...) {
        return false;
    }
}
void SaveCapture() {
    char path[MAX_PATH]{};
    if (!CapturePath(path)) return;
    std::FILE* file = std::fopen(path, "wb");
    if (!file) return;
    std::fwrite(g_captured_element, 1, kElementStructBytes, file);
    std::fwrite(g_captured_verify, 1, kVerifyStructBytes, file);
    std::fclose(file);
}
void LoadCapture() {
    char path[MAX_PATH]{};
    if (!CapturePath(path)) return;
    std::FILE* file = std::fopen(path, "rb");
    if (!file) return;
    std::uint8_t element[kElementStructBytes]{};
    std::uint8_t verify[kVerifyStructBytes]{};
    const auto got = std::fread(element, 1, kElementStructBytes, file);
    const auto got2 = std::fread(verify, 1, kVerifyStructBytes, file);
    std::fclose(file);
    if (got == kElementStructBytes && got2 == kVerifyStructBytes) {
        std::memcpy(g_captured_element, element, kElementStructBytes);
        std::memcpy(g_captured_verify, verify, kVerifyStructBytes);
        g_captured.store(true, std::memory_order_release);
        g_capture_saved.store(true, std::memory_order_release);
    }
}
// ---------------------------------------------------------------------------
// Element creation chain. Measured 06:54: eating a dumpling does NOT go through
// AliveElementSystem.InjectElement (inject=0), it goes through
// BuffElement.ExecuteInjectElements (injExec=7) -> BaseElement.ParseChild(...)
// and the change is reported with BattleService.AddBuffInfo.
//
//   BaseElement.ParseChild(UObjectId)         protected, structure by hidden ptr
//   BaseElement.ParseChild(ConfigObject)      protected, 1 reference
//   BaseElement.SetChildElement(IElement)     virtual, 1 reference
//   BaseElement.OnSycServerElementData(SCElementDataSync)  1 reference (inbound)
//   LockHpElement.LockHp(Int32,Int32,Int32,Boolean)  public static, returns UInt64
//   LockHpElement.Execute()                   virtual, no arguments
//
// LockHp disassembly (0x19245D0) calls EntityManager.GetEntity with its first
// argument, then ConfigManager.GetElement with the constant 0x2A09C6B2, so it is
// "create the common lock element on this entity id". That is the cleanest way to
// give a boss a real LockHpElement instead of hand-editing the lock dictionary.
// ---------------------------------------------------------------------------
std::uintptr_t g_lockhp_orig{};
CabbirdGenerationHandleV1 g_lockhp_handle{};
std::atomic<std::uint32_t> g_lockhp_calls{};
std::atomic<std::int32_t> g_lockhp_a{}, g_lockhp_b{}, g_lockhp_c{}, g_lockhp_flag{};
std::uint64_t __fastcall LockHpDetour(std::int32_t a, std::int32_t b, std::int32_t c, bool flag,
    void* method) noexcept {
    g_lockhp_calls.fetch_add(1, std::memory_order_relaxed);
    g_lockhp_a.store(a, std::memory_order_relaxed);
    g_lockhp_b.store(b, std::memory_order_relaxed);
    g_lockhp_c.store(c, std::memory_order_relaxed);
    g_lockhp_flag.store(flag ? 1 : 0, std::memory_order_relaxed);
    if (g_lockhp_orig)
        return reinterpret_cast<std::uint64_t(__fastcall*)(std::int32_t, std::int32_t,
            std::int32_t, bool, void*)>(g_lockhp_orig)(a, b, c, flag, method);
    return 0;
}
std::uintptr_t g_parseu_orig{};
CabbirdGenerationHandleV1 g_parseu_handle{};
std::atomic<std::uint32_t> g_parseu_calls{};
std::atomic<std::int64_t> g_parseu_local{};
Object* __fastcall ParseChildUObjectDetour(void* self, const void* object_id, void* method) noexcept {
    g_parseu_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        if (object_id) {
            std::int64_t local{};
            std::memcpy(&local, object_id, sizeof(local)); // UObjectId.localId @+0
            g_parseu_local.store(local, std::memory_order_relaxed);
        }
    } catch (...) {}
    if (g_parseu_orig)
        return reinterpret_cast<Object*(__fastcall*)(void*, const void*, void*)>(g_parseu_orig)(
            self, object_id, method);
    return nullptr;
}
std::uintptr_t g_parsec_orig{};
CabbirdGenerationHandleV1 g_parsec_handle{};
std::atomic<std::uint32_t> g_parsec_calls{};
// Recent uids this plugin injected. ExecuteInjectElements runs on the PREVIOUS
// injection (measured 10:40:01: executing uid ...478 while the newest was
// ...475), so a single "newest uid" makes every comparison miss by one
// generation. The ring also decides whether a child element was created by our
// own dumpling buff.
std::mutex g_our_uid_mutex;
std::uint64_t g_our_recent[8]{};
std::uint32_t g_our_recent_pos{};
void NoteOurUid(std::uint64_t uid) {
    if (uid == 0) return;
    std::scoped_lock guard(g_our_uid_mutex);
    g_our_recent[g_our_recent_pos++ % 8] = uid;
}
bool IsOurRecentUid(std::uint64_t uid) {
    if (uid == 0) return false;
    std::scoped_lock guard(g_our_uid_mutex);
    for (const auto known : g_our_recent)
        if (known == uid) return true;
    return false;
}
std::atomic<std::uint32_t> g_child_logged{};
// Set while our InjectElement call is on the stack. The game creates the
// element and runs BuffElement.ExecuteInjectElements synchronously INSIDE that
// call (measured 10:41:44: uid ...559 injected and executed in the same
// instant), which is before the plugin can read the new uid back, so an
// uid-only match always misses.
std::atomic_bool g_inject_in_flight{};
Object* __fastcall ParseChildConfigDetour(void* self, void* config, void* method) noexcept {
    g_parsec_calls.fetch_add(1, std::memory_order_relaxed);
    auto* child = g_parsec_orig
        ? reinterpret_cast<Object*(__fastcall*)(void*, void*, void*)>(g_parsec_orig)(
              self, config, method)
        : nullptr;
    try {
        if (self != nullptr && child != nullptr) {
            const auto* raw = static_cast<const std::uint8_t*>(
                static_cast<const void*>(self));
            {
                const auto parent_cfg =
                    *reinterpret_cast<const std::int32_t*>(raw + 0xD8);
                const auto parent_uid =
                    *reinterpret_cast<const std::uint64_t*>(raw + 0xB0);
                const auto ours = parent_cfg == 300000 &&
                    (g_inject_in_flight.load(std::memory_order_relaxed) ||
                     IsOurRecentUid(parent_uid));
                const auto* craw = static_cast<const std::uint8_t*>(
                    static_cast<const void*>(child));
                const auto child_cfg =
                    *reinterpret_cast<const std::int32_t*>(craw + 0xD8);
                const auto child_uid =
                    *reinterpret_cast<const std::uint64_t*>(craw + 0xB0);
                if (g_child_logged.fetch_add(1, std::memory_order_relaxed) < 120 &&
                    g_core && g_core->log) {
                    const auto msg = std::string("parseChild: parentCfg=") +
                        std::to_string(parent_cfg) + (ours ? " OURS " : " ") +
                        "childCfg=" + std::to_string(child_cfg) +
                        " childUid=" + std::to_string(child_uid);
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(msg));
                }
            }
        }
    } catch (...) {}
    return child;
}
std::uintptr_t g_setchild_orig{};
CabbirdGenerationHandleV1 g_setchild_handle{};
std::atomic<std::uint32_t> g_setchild_calls{};
void __fastcall SetChildDetour(void* self, void* element, void* method) noexcept {
    g_setchild_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        if (self != nullptr && element != nullptr) {
            const auto* raw = static_cast<const std::uint8_t*>(
                static_cast<const void*>(self));
            {
                const auto parent_cfg =
                    *reinterpret_cast<const std::int32_t*>(raw + 0xD8);
                const auto parent_uid =
                    *reinterpret_cast<const std::uint64_t*>(raw + 0xB0);
                const auto ours = parent_cfg == 300000 &&
                    (g_inject_in_flight.load(std::memory_order_relaxed) ||
                     IsOurRecentUid(parent_uid));
                const auto* craw = static_cast<const std::uint8_t*>(
                    static_cast<const void*>(element));
                const auto child_cfg =
                    *reinterpret_cast<const std::int32_t*>(craw + 0xD8);
                // 0x48/0x4C/0x50 are BaseElement's attacker/execute/source ids.
                const auto who = std::to_string(
                    *reinterpret_cast<const std::int32_t*>(craw + 0x4C));
                if (g_child_logged.fetch_add(1, std::memory_order_relaxed) < 120 &&
                    g_core && g_core->log) {
                    const auto msg = std::string("setChild: parentCfg=") +
                        std::to_string(parent_cfg) + (ours ? " OURS " : " ") +
                        "childCfg=" + std::to_string(child_cfg) + " childExec=" + who;
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(msg));
                }
            }
        }
    } catch (...) {}
    if (g_setchild_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*)>(g_setchild_orig)(
            self, element, method);
}
std::uintptr_t g_elemsync_orig{};
CabbirdGenerationHandleV1 g_elemsync_handle{};
std::atomic<std::uint32_t> g_elemsync_calls{};
void __fastcall ElemSyncDetour(void* self, void* data, void* method) noexcept {
    g_elemsync_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_elemsync_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*)>(g_elemsync_orig)(
            self, data, method);
}
std::uintptr_t g_lockexec_orig{};
CabbirdGenerationHandleV1 g_lockexec_handle{};
// Capture the game's own element-removal path (see the hook registration).
std::uintptr_t g_clearelem_orig{}, g_lockreset_orig{};
CabbirdGenerationHandleV1 g_clearelem_handle{}, g_lockreset_handle{};
void __fastcall ClearElementDetour(void* self, void* element, void* method) noexcept {
    try {
        if (element != nullptr) {
            const auto* raw = static_cast<const std::uint8_t*>(
                static_cast<const void*>(element));
            const auto cfg = *reinterpret_cast<const std::int32_t*>(raw + 0xD8);
            const auto uid = *reinterpret_cast<const std::uint64_t*>(raw + 0xB0);
            const auto lock_id = *reinterpret_cast<const std::int32_t*>(raw + 0x240);
            if (g_core && g_core->log) {
                const auto msg = "clearElement: cfg=" + std::to_string(cfg) +
                    " uid=" + std::to_string(uid) +
                    " lockId=" + std::to_string(lock_id);
                g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    StringView(msg));
            }
        }
    } catch (...) {}
    if (g_clearelem_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*)>(g_clearelem_orig)(
            self, element, method);
}
void __fastcall LockResetDetour(void* self, void* method) noexcept {
    try {
        if (self != nullptr) {
            const auto* raw = static_cast<const std::uint8_t*>(
                static_cast<const void*>(self));
            const auto cfg = *reinterpret_cast<const std::int32_t*>(raw + 0xD8);
            const auto lock_id = *reinterpret_cast<const std::int32_t*>(raw + 0x240);
            if (g_core && g_core->log) {
                const auto msg = "lockReset: cfg=" + std::to_string(cfg) +
                    " lockId=" + std::to_string(lock_id);
                g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    StringView(msg));
            }
        }
    } catch (...) {}
    if (g_lockreset_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_lockreset_orig)(self, method);
}
std::atomic<std::uint32_t> g_lockexec_calls{};
std::atomic<std::uint32_t> g_lockexec_dumpling{}, g_lockexec_ours{}, g_lockexec_other{};
std::mutex g_lockexec_log_mutex;
std::set<std::uint64_t> g_lockexec_logged;
void __fastcall LockExecDetour(void* self, void* method) noexcept {
    g_lockexec_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        if (self != nullptr) {
            const auto* raw = static_cast<const std::uint8_t*>(self);
            const auto cfg = *reinterpret_cast<const std::int32_t*>(raw + 0xD8);
            if (cfg == 600087) {
                g_lockexec_dumpling.fetch_add(1, std::memory_order_relaxed);
            } else if (cfg == 705283762) {
                g_lockexec_ours.fetch_add(1, std::memory_order_relaxed);
            } else {
                g_lockexec_other.fetch_add(1, std::memory_order_relaxed);
            }
            if ((cfg == 600087 || cfg == 705283762) && g_core && g_core->log) {
                const auto uid = *reinterpret_cast<const std::uint64_t*>(raw + 0xB0);
                const auto p_attacker = *reinterpret_cast<const std::int32_t*>(raw + 0x48);
                const auto p_execute = *reinterpret_cast<const std::int32_t*>(raw + 0x4C);
                const auto p_source = *reinterpret_cast<const std::int32_t*>(raw + 0x50);
                const auto p_source_player =
                    *reinterpret_cast<const std::int32_t*>(raw + 0x54);
                const auto low = *reinterpret_cast<const std::int32_t*>(raw + 0x234);
                const auto high = *reinterpret_cast<const std::int32_t*>(raw + 0x238);
                const auto lock_total = raw[0x23C];
                const auto lock_id = *reinterpret_cast<const std::int32_t*>(raw + 0x240);
                std::scoped_lock guard(g_lockexec_log_mutex);
                if (g_lockexec_logged.insert(uid).second) {
                    const auto msg = "lockExec: cfg=" + std::to_string(cfg) +
                        " uid=" + std::to_string(uid) +
                        " attacker=" + std::to_string(p_attacker) +
                        " execute=" + std::to_string(p_execute) +
                        " source=" + std::to_string(p_source) +
                        " sourcePlayer=" + std::to_string(p_source_player) +
                        " low=" + std::to_string(low) +
                        " high=" + std::to_string(high) +
                        " total=" + std::to_string(lock_total) +
                        " lockId=" + std::to_string(lock_id);
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(msg));
                }
            }
        }
    } catch (...) {}
    if (g_lockexec_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_lockexec_orig)(self, method);
}
std::uintptr_t g_hpidx1_orig{}, g_hpidx2_orig{};
CabbirdGenerationHandleV1 g_hpidx1_handle{}, g_hpidx2_handle{};
std::atomic<std::uint32_t> g_hpidx1_calls{}, g_hpidx2_calls{};
// MultipleHpInfoHandler.OnHpIndexChange(AliveProperty, Int32, Int32, ObjBattlePhaseInfo)
void __fastcall HpIndexChange1Detour(void* self, void* property, std::int32_t a,
    std::int32_t b, void* info, void* method) noexcept {
    g_hpidx1_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_core && g_core->log) {
        const auto msg = "hpIndexChange: a=" + std::to_string(a) +
            " b=" + std::to_string(b);
        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(msg));
    }
    if (g_hpidx1_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, std::int32_t, std::int32_t,
            void*, void*)>(g_hpidx1_orig)(self, property, a, b, info, method);
}
// MultipleHpInfoHandler.OnHpIndexChange(AliveData, Int32) static
void __fastcall HpIndexChange2Detour(void* data, std::int32_t a, void* method) noexcept {
    g_hpidx2_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_core && g_core->log) {
        const auto msg = "hpIndexChange(data): a=" + std::to_string(a);
        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(msg));
    }
    if (g_hpidx2_orig)
        reinterpret_cast<void(__fastcall*)(void*, std::int32_t, void*)>(g_hpidx2_orig)(
            data, a, method);
}
std::uintptr_t g_triggerdead_orig{}, g_removebf_orig{}, g_removeinternal_orig{}, g_waitdelete_orig{};
std::uintptr_t g_checkhp_orig{};
CabbirdGenerationHandleV1 g_checkhp_handle{};
std::atomic<std::uint32_t> g_checkhp_calls{};
// MultipleHpInfoHandlerUtility.CheckMultipleHpByServerData(AliveData, ObjBattlePhaseInfo)
// Entry that consumes the server's phase HP packet; log so we can see whether it fires
// around a death.
void __fastcall CheckMultipleHpDetour(void* alive_data, void* info, void* method) noexcept {
    g_checkhp_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_core && g_core->log) {
        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            StringView("checkMultipleHpByServerData"));
    }
    if (g_checkhp_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*)>(g_checkhp_orig)(
            alive_data, info, method);
}
std::uintptr_t g_cpexec_orig{}, g_cpreset_orig{};
CabbirdGenerationHandleV1 g_cpexec_handle{}, g_cpreset_handle{};
// AliveProperty.SetHp(Single, Boolean) -- RVA 0x18037C0, instance method with
// the float in xmm1 and the bool in r8b. This is the ONLY place HP is written:
// the server phase packet, the damage path and the death path all end here.
// Measured 12:05-12:06 on 310054: clamping DamageRecord (0x70/0x6C/0xBC, and
// later the primary 0x18) left cancelled == nonzero (209/209) while the bar
// still fell and the boss died. So the clamp has to sit on the writer.
std::uintptr_t g_sethp_orig{};
CabbirdGenerationHandleV1 g_sethp_handle{};
std::atomic<std::uint32_t> g_sethp_calls{}, g_sethp_clamped{};
void __fastcall SetHpDetour(void* self, float value, bool notify, void* method) noexcept {
    g_sethp_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        // BaseProperty.entityId sits at 0x10, so the owner is known directly.
        // Matching by property pointer (the previous attempt) never fired:
        // measured 12:08-12:11, no setHpClamped line at all while the boss
        // visibly dipped below its floor and got restored by A2.
        std::int32_t owner_id = 0;
        if (self != nullptr) {
            owner_id = *reinterpret_cast<const std::int32_t*>(
                static_cast<const std::uint8_t*>(self) + 0x10);
        }
        auto* slot = owner_id > 0 ? FindGuardedById(owner_id) : nullptr;
        if (slot == nullptr)
            slot = FindGuardedByProperty(reinterpret_cast<std::uintptr_t>(self));
        if (slot != nullptr) {
            if (slot->category.load(std::memory_order_relaxed) ==
                static_cast<std::int32_t>(Category::Boss)) {
                const auto floor_hp = slot->bar_floor.load(std::memory_order_relaxed);
                if (floor_hp > 0.0f && value < floor_hp) {
                    value = floor_hp;
                    notify = true;
                    g_sethp_clamped.fetch_add(1, std::memory_order_relaxed);
                    LogOnce((static_cast<std::uint64_t>(
                                slot->id.load(std::memory_order_relaxed)) << 8) | 14,
                        "setHpClamped: entity=" + std::to_string(
                            slot->id.load(std::memory_order_relaxed)) +
                            " floor=" + std::to_string(static_cast<int>(floor_hp)));
                } else {
                    // Proof that the hook really sees this boss: one line per
                    // entity, so "no setHpClamped" can be read as "the write
                    // never went below the floor" instead of "hook missed it".
                    LogOnce((static_cast<std::uint64_t>(
                                slot->id.load(std::memory_order_relaxed)) << 8) | 16,
                        "setHpSeen: entity=" + std::to_string(
                            slot->id.load(std::memory_order_relaxed)) +
                            " value=" + std::to_string(static_cast<int>(value)) +
                            " floor=" + std::to_string(static_cast<int>(floor_hp)));
                }
            }
        }
    } catch (...) {}
    if (g_sethp_orig)
        reinterpret_cast<void(__fastcall*)(void*, float, bool, void*)>(g_sethp_orig)(
            self, value, notify, method);
}
std::atomic<std::uint32_t> g_cpexec_calls{}, g_cpreset_calls{};
std::mutex g_change_prop_log_mutex;
std::set<std::uint64_t> g_change_prop_logged;
// ChangePropertyElement.OnExecuteElement(ChangePropertyInfo, Single&, Single&, Int32)
// and OnElementReset(ChangePropertyInfo, Single&) are two of the SetHp callers in
// the call graph. If a killing blow comes from an element changing a property, it
// shows up here together with the boss entity id.
void __fastcall ChangePropExecDetour(void* self, void* info, void* f1, void* f2,
    std::int32_t kind, void* method) noexcept {
    g_cpexec_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        if (self != nullptr && g_core && g_core->log) {
            const auto* raw = static_cast<const std::uint8_t*>(self);
            const auto exec_id = *reinterpret_cast<const std::int32_t*>(raw + 0x4C);
            const auto src_id = *reinterpret_cast<const std::int32_t*>(raw + 0x50);
            if (IsGuardedBossId(exec_id) || IsGuardedBossId(src_id)) {
                const auto uid = *reinterpret_cast<const std::uint64_t*>(raw + 0xB0);
                const auto cfg = *reinterpret_cast<const std::int32_t*>(raw + 0xD8);
                std::scoped_lock guard(g_change_prop_log_mutex);
                if (g_change_prop_logged.insert(uid ^ 0x100000000ULL).second) {
                    const auto v1 = f1 ? *reinterpret_cast<const float*>(f1) : 0.0f;
                    const auto v2 = f2 ? *reinterpret_cast<const float*>(f2) : 0.0f;
                    const auto msg = "changePropExec: cfg=" + std::to_string(cfg) +
                        " uid=" + std::to_string(uid) +
                        " exec=" + std::to_string(exec_id) +
                        " src=" + std::to_string(src_id) +
                        " v1=" + std::to_string(v1) +
                        " v2=" + std::to_string(v2) +
                        " kind=" + std::to_string(kind);
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(msg));
                }
            }
        }
    } catch (...) {}
    if (g_cpexec_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*, void*, std::int32_t,
            void*)>(g_cpexec_orig)(self, info, f1, f2, kind, method);
}
void __fastcall ChangePropResetDetour(void* self, void* info, void* f, void* method) noexcept {
    g_cpreset_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        if (self != nullptr && g_core && g_core->log) {
            const auto* raw = static_cast<const std::uint8_t*>(self);
            const auto exec_id = *reinterpret_cast<const std::int32_t*>(raw + 0x4C);
            const auto src_id = *reinterpret_cast<const std::int32_t*>(raw + 0x50);
            if (IsGuardedBossId(exec_id) || IsGuardedBossId(src_id)) {
                const auto uid = *reinterpret_cast<const std::uint64_t*>(raw + 0xB0);
                const auto cfg = *reinterpret_cast<const std::int32_t*>(raw + 0xD8);
                std::scoped_lock guard(g_change_prop_log_mutex);
                if (g_change_prop_logged.insert(uid ^ 0x200000000ULL).second) {
                    const auto v = f ? *reinterpret_cast<const float*>(f) : 0.0f;
                    const auto msg = "changePropReset: cfg=" + std::to_string(cfg) +
                        " uid=" + std::to_string(uid) +
                        " exec=" + std::to_string(exec_id) +
                        " src=" + std::to_string(src_id) +
                        " v=" + std::to_string(v);
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(msg));
                }
            }
        }
    } catch (...) {}
    if (g_cpreset_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*, void*)>(g_cpreset_orig)(
            self, info, f, method);
}
CabbirdGenerationHandleV1 g_triggerdead_handle{}, g_removebf_handle{}, g_removeinternal_handle{},
    g_waitdelete_handle{};
std::atomic<std::uint32_t> g_triggerdead_calls{}, g_removebf_calls{}, g_removeinternal_calls{},
    g_waitdelete_calls{}, g_waitdelete_boss{};
void __fastcall TriggerDeadDetour(std::int32_t id, void* method) noexcept {
    g_triggerdead_calls.fetch_add(1, std::memory_order_relaxed);
    // Earliest client-side death entry (EntityManager.TriggerDead) and the one
    // that actually fires in these fights: measured 12:11:11.905, entities
    // 94406 and 94597 got it in the SAME millisecond while 94597 sat on its
    // 9 % floor (30719) -- a server batch, not damage. Suppress it for a
    // guarded boss; the removal gate then keeps the entity in the world.
    if (kBlockDeath && IsGuardedBossId(id)) {
        // Also arm the removal gate: ShouldBlockRemoval only keeps a boss whose
        // death was suppressed, and blocking TriggerDead means AliveStateNetwork
        // .Dead never runs, so without this the entity is deleted anyway
        // (measured 12:14:38: triggerDead blocked, then removed).
        NoteDeathSuppressed(id);
        {
            std::string ring;
            for (const auto& slot : g_recent_recv_ids)
                ring += std::to_string(slot.load(std::memory_order_relaxed)) + ",";
            LogOnce((static_cast<std::uint64_t>(id) << 8) | 17,
                "death packet ring: entity=" + std::to_string(id) + " ids=" + ring);
        }
        LogOnce((static_cast<std::uint64_t>(id) << 8) | 15,
            "triggerDead blocked: entity=" + std::to_string(id));
        return;
    }
    if (g_core && g_core->log) {
        const auto msg = "triggerDead: id=" + std::to_string(id);
        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(msg));
    }
    if (g_triggerdead_orig)
        reinterpret_cast<void(__fastcall*)(std::int32_t, void*)>(g_triggerdead_orig)(
            id, method);
}
void __fastcall RemoveBattleFieldDetour(std::int32_t id, void* method) noexcept {
    g_removebf_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_core && g_core->log) {
        const auto msg = "removeBattleField: id=" + std::to_string(id);
        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(msg));
    }
    if (g_removebf_orig)
        reinterpret_cast<void(__fastcall*)(std::int32_t, void*)>(g_removebf_orig)(
            id, method);
}
void __fastcall RemoveInternalDetour(std::int32_t id, void* method) noexcept {
    g_removeinternal_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_core && g_core->log) {
        const auto msg = "removeEntityInternal: id=" + std::to_string(id);
        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(msg));
    }
    if (g_removeinternal_orig)
        reinterpret_cast<void(__fastcall*)(std::int32_t, void*)>(g_removeinternal_orig)(
            id, method);
}
void __fastcall WaitDeleteDetour(void* self, void* method) noexcept {
    g_waitdelete_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        if (auto* slot = FindGuarded(reinterpret_cast<std::uintptr_t>(self));
            slot != nullptr && slot->category.load(std::memory_order_relaxed) ==
                static_cast<std::int32_t>(Category::Boss)) {
            g_waitdelete_boss.fetch_add(1, std::memory_order_relaxed);
            if (g_core && g_core->log) {
                const auto msg = "boss WaitDelete: entity=" +
                    std::to_string(slot->id.load(std::memory_order_relaxed));
                g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(msg));
            }
        }
    } catch (...) {}
    if (g_waitdelete_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_waitdelete_orig)(self, method);
}
void __fastcall InjectDetour(std::int32_t a, std::int32_t b, std::int32_t c, std::int32_t d,
    const void* element, const void* verify, void* list1, std::int32_t e, void* list2,
    std::int32_t f, std::uint64_t g, std::int32_t h, void* method) noexcept {
    g_inject_calls.fetch_add(1, std::memory_order_relaxed);
    g_inject_a.store(a, std::memory_order_relaxed);
    g_inject_b.store(b, std::memory_order_relaxed);
    g_inject_c.store(c, std::memory_order_relaxed);
    g_inject_d.store(d, std::memory_order_relaxed);
    g_inject_g.store(static_cast<std::int64_t>(g), std::memory_order_relaxed);
    try {
        // Only the dumpling buff is worth persisting; other calls use different
        // configs and reusing their bytes would be wrong.
        if (element != nullptr && a == 300000) {
            std::memcpy(g_captured_element, element, kElementStructBytes);
            if (verify != nullptr) std::memcpy(g_captured_verify, verify, kVerifyStructBytes);
            g_captured.store(true, std::memory_order_relaxed);
            // Do not touch the filesystem from a detour: mark it and let Update
            // persist once.
            g_capture_saved.store(false, std::memory_order_relaxed);
        }
    } catch (...) {}
    if (g_inject_orig)
        reinterpret_cast<void(__fastcall*)(std::int32_t, std::int32_t, std::int32_t,
            std::int32_t, const void*, const void*, void*, std::int32_t, void*,
            std::int32_t, std::uint64_t, std::int32_t, void*)>(g_inject_orig)(
            a, b, c, d, element, verify, list1, e, list2, f, g, h, method);
}
void __fastcall AddBuffDetour(void* info, void* method) noexcept {
    g_addbuff_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        auto* raw = static_cast<std::uint8_t*>(info);
        if (raw != nullptr) {
            if (raw[0x20] != 0) {
                std::int32_t op{};
                std::memcpy(&op, raw + 0x24, sizeof(op));
                g_addbuff_op.store(op, std::memory_order_relaxed);
            }
            if (raw[0x28] != 0) {
                std::uint64_t tar{};
                std::memcpy(&tar, raw + 0x30, sizeof(tar));
                g_addbuff_tar.store(static_cast<std::int64_t>(tar),
                    std::memory_order_relaxed);
            }
            if (raw[0x48] != 0) {
                std::uint64_t unique{};
                std::memcpy(&unique, raw + 0x50, sizeof(unique));
                g_addbuff_unique.store(static_cast<std::int64_t>(unique),
                    std::memory_order_relaxed);
            }
        }
    } catch (...) {}
    if (g_addbuff_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_addbuff_orig)(info, method);
}
// BuffElement.ExecuteInjectElements(): the step that injects the child
// LockHpElement. No arguments, so this is a safe observation point (the
// 12-argument InjectElement itself is NOT hooked: two large value types are
// passed by value and forwarding them crashed twice).
std::uintptr_t g_injexec_orig{};
CabbirdGenerationHandleV1 g_injexec_handle{};
std::atomic<std::uint32_t> g_injexec_calls{};
// Decisive probe for "does OUR injected BuffElement actually run
// ExecuteInjectElements". The uid the game assigns to the element we inject is
// captured in InjectDumplingBuff; here we compare it against the element this
// callback is running on. Without this, g_injexec_calls only says that SOME
// element ran -- at exactly our 5 s injection cadence (measured 10:25-10:29,
// 4 -> 52 in 4 min), which is suggestive but not proof.
std::atomic<std::uint64_t> g_our_element_uid{};
std::atomic<std::uint32_t> g_our_injexec_hits{};
std::atomic<std::uint32_t> g_our_injexec_logged{};
std::atomic<std::uint32_t> g_other_injexec_logged{};
void __fastcall InjectExecDetour(void* self, void* method) noexcept {
    g_injexec_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        const auto newest = g_our_element_uid.load(std::memory_order_relaxed);
        if (self != nullptr) {
            const auto* raw = static_cast<const std::uint8_t*>(
                static_cast<const void*>(self));
            const auto cfg = *reinterpret_cast<const std::int32_t*>(raw + 0xD8);
            const auto uid = *reinterpret_cast<const std::uint64_t*>(raw + 0xB0);
            const bool ours = cfg == 300000 &&
                (g_inject_in_flight.load(std::memory_order_relaxed) ||
                 IsOurRecentUid(uid));
            if (ours) {
                g_our_injexec_hits.fetch_add(1, std::memory_order_relaxed);
                if (g_our_injexec_logged.fetch_add(1, std::memory_order_relaxed) < 80 &&
                    g_core && g_core->log) {
                    const auto msg = "injExec OURS: cfg=300000 uid=" + std::to_string(uid) +
                        " via=" +
                        (g_inject_in_flight.load(std::memory_order_relaxed) ? "inflight"
                                                                           : "uid") +
                        " (our injected dumpling buff ran)";
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(msg));
                }
            } else if (cfg == 300000) {
                // Some OTHER 300000 ran (a real dumpling, or the player's
                // permanent element). Logged once per uid, capped, so the
                // comparison against "ours" stays readable.
                if (g_other_injexec_logged.fetch_add(1, std::memory_order_relaxed) < 80 &&
                    g_core && g_core->log) {
                    const auto msg = "injExec 300000 (not ours): uid=" + std::to_string(uid) +
                        " newest=" + std::to_string(newest);
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(msg));
                }
            }
        }
    } catch (...) {}
    if (g_injexec_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_injexec_orig)(self, method);
}
void __fastcall SendBattleInfoDetour(bool flag, void* method) noexcept {
    g_sendbi_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_sendbi_orig)
        reinterpret_cast<void(__fastcall*)(bool, void*)>(g_sendbi_orig)(flag, method);
}
void __fastcall RecvDetour(void* self, void* message, void* method) noexcept {
    g_recv_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        if (message) {
            std::uint16_t id{};
            std::memcpy(&id, reinterpret_cast<const void*>(
                reinterpret_cast<std::uintptr_t>(message) + 2), sizeof(id));
            g_recv_last.store(id, std::memory_order_relaxed);
            NoteMsgId(id);
        }
    } catch (...) {}
    if (g_recv_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*)>(g_recv_orig)(
            self, message, method);
}

bool ShouldBlockRemoval(std::int32_t id) {
    // Block removal (a326dff behavior, requested 10:14) but only for a boss we
    // have just suppressed the death of. Measured 10:22:34.365: blocking the
    // freshly spawned 92082 (alive 1.5 s, never death-touched) left another
    // ghost, so "any guarded boss" is too wide. A boss whose Dead callback we
    // dropped is the only one worth keeping in the world.
    if (!kBlockRemoval) return false;   // 1:1 dumpling chain: no removal gate
    if (!IsGuardedBossId(id)) return false;
    bool block = false;
    {
        std::scoped_lock guard(g_suppress_mutex);
        auto it = g_suppress.find(id);
        if (it != g_suppress.end()) {
            const auto age = Clock::now() - it->second.first;
            // 20 s / 1 block instead of 120 s / 3: keeping a suppressed boss for
            // two minutes left a static ghost on screen next to the freshly
            // spawned boss ("2 entities", reported 12:49). Release quickly so
            // the game cleans it up.
            if (age > std::chrono::seconds(20) || it->second.second >= 1) {
                // Expired, or we already kept it three times: hand the entity
                // back so a ghost can never pile up forever.
                g_suppress.erase(it);
                // Remember it: the lock pass re-registers every guarded boss
                // (measured 12:52:39, ghosts 96145/96535 came back), which would
                // suppress them again and the ghost would live forever.
                if (g_released.size() < 256) g_released.insert(id);
            } else {
                ++it->second.second;
                block = true;
            }
        }
    }
    if (block) {
        LogOnce((static_cast<std::uint64_t>(id) << 8) | 10,
            "boss removal blocked: entity=" + std::to_string(id));
        return true;
    }
    return false;
}
void __fastcall RemoveEntityDetour(std::int32_t id, void* method) noexcept {
    g_remove_calls.fetch_add(1, std::memory_order_relaxed);
    g_remove_last.store(id, std::memory_order_relaxed);
    try {
        if (ShouldBlockRemoval(id)) {
            g_remove_blocked.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    } catch (...) {}
    if (g_remove_orig)
        reinterpret_cast<void(__fastcall*)(std::int32_t, void*)>(g_remove_orig)(id, method);
}
void __fastcall RemoveImmediateDetour(std::int32_t id, void* method) noexcept {
    g_remove_calls.fetch_add(1, std::memory_order_relaxed);
    g_remove_last.store(id, std::memory_order_relaxed);
    try {
        if (ShouldBlockRemoval(id)) {
            g_remove_blocked.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    } catch (...) {}
    if (g_remove_now_orig)
        reinterpret_cast<void(__fastcall*)(std::int32_t, void*)>(g_remove_now_orig)(id, method);
}
// Entity-level death callbacks. AliveStateNetwork.Dead was already suppressed for
// guarded bosses, yet the game kept settling the kill (measured 05:19: Dead
// hit=1, OnEntityDead never called for the boss, removeBlocked=8, rewards still
// granted). AliveEntity.OnDead/OnDying are the per-entity callbacks that drive
// the visual death and the rewards hand-off, so they are the missing gate.
std::uintptr_t g_ondead_orig{}, g_ondying_orig{};
CabbirdGenerationHandleV1 g_ondead_handle{}, g_ondying_handle{};
std::atomic<std::uint32_t> g_ondead_calls{}, g_ondead_blocked{};
std::atomic<std::uint32_t> g_ondying_calls{}, g_ondying_blocked{};
// OnDying is re-entered by the game while it is suppressed: measured 09:20:50,
// thousands of calls per second for one boss. Blocking it is what the 08:00
// success did, but logging every call flooded the runtime log. Two guards here:
//   * the log line goes through LogOnce (one line per entity), and
//   * if the game retries the same entity more than kOnDyingRetryPerSecond
//     times in a second the call is forwarded, so a suppressed OnDying can
//     never spin the game forever.
// Namespace scope on purpose: function-local statics with non-trivial
// destructors make this loader reject the plugin (unsupported-static-tls).
constexpr std::uint32_t kOnDyingRetryPerSecond = 120;
std::mutex g_ondying_flood_mutex;
std::map<std::int32_t, std::pair<Clock::time_point, std::uint32_t>> g_ondying_flood;

bool OnDyingFloodRelease(std::int32_t id) {
    std::scoped_lock guard(g_ondying_flood_mutex);
    if (g_ondying_flood.size() > 256) g_ondying_flood.clear();
    auto& state = g_ondying_flood[id];
    const auto now = Clock::now();
    if (state.first == Clock::time_point{} ||
        now - state.first > std::chrono::seconds(1)) {
        state.first = now;
        state.second = 0;
    }
    return ++state.second > kOnDyingRetryPerSecond;
}
void __fastcall OnDeadDetour(void* self, void* method) noexcept {
    g_ondead_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        // Entity-level death gate (present in 94398ea / 08:00 success).
        if (IsGuardedBossSelf(self)) {
            g_ondead_blocked.fetch_add(1, std::memory_order_relaxed);
            LogOnce((static_cast<std::uint64_t>(AliveEntityId(self)) << 8) | 8,
                "boss OnDead blocked: entity=" + std::to_string(AliveEntityId(self)));
            return;
        }
    } catch (...) {}
    if (g_ondead_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_ondead_orig)(self, method);
}
void __fastcall OnDyingDetour(void* self, void* method) noexcept {
    g_ondying_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        // Requested again at 10:14: suppress the dying callback, but keep the
        // log to one line per entity and release the call if the game retries
        // it faster than kOnDyingRetryPerSecond (see the comment above).
        if (IsGuardedBossSelf(self)) {
            const auto id = AliveEntityId(self);
            g_ondying_blocked.fetch_add(1, std::memory_order_relaxed);
            LogOnce((static_cast<std::uint64_t>(id) << 8) | 9,
                "boss OnDying blocked: entity=" + std::to_string(id));
            if (!OnDyingFloodRelease(id)) return;
            LogOnce((static_cast<std::uint64_t>(id) << 8) | 11,
                "boss OnDying released (retry flood): entity=" + std::to_string(id));
        }
    } catch (...) {}
    if (g_ondying_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_ondying_orig)(self, method);
}
// MultipleHpInfoHandler.ApplyServerPhaseHp(AliveProperty, ObjBattlePhaseInfo)
// is where the server's per-phase HP reaches the client, and it calls
// AliveProperty.SetHp at 0x1818037E0/0x1818037C0. SetHp ignores the local lock
// dictionary (documented at the top of this file), which is why multi-bar bosses
// like 400062/400070 died while 400065 held: measured 05:33-05:36, lock=100/10000/100
// was in place and the boss still reached 0.
//
// Both parameters are reference types, so this hook is safe. For a boss this
// plugin holds, the phase update is dropped: the client keeps its own HP and the
// lock pass keeps writing the floor back. That is the only way to stop a
// server-side HP write from overruling the local lock.
std::uintptr_t g_phase_orig{};
CabbirdGenerationHandleV1 g_phase_handle{};
std::atomic<std::uint32_t> g_phase_calls{}, g_phase_blocked{};
void __fastcall PhaseHpDetour(void* self, void* property, void* info, void* method) noexcept {
    g_phase_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        // Count only. Dropping the phase update made the client miss the phase
        // change entirely (the bar would stay on phase 0), and the estimate in
        // GuardRecord needs the new bar's maximum. The floor is enforced on the
        // reported damage instead.
        auto* slot = FindGuardedByProperty(reinterpret_cast<std::uintptr_t>(property));
        if (slot != nullptr &&
            slot->category.load(std::memory_order_relaxed) ==
                static_cast<std::int32_t>(Category::Boss)) {
            g_phase_blocked.fetch_add(1, std::memory_order_relaxed);
        }
    } catch (...) {}
    if (g_phase_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*, void*, void*)>(g_phase_orig)(
            self, property, info, method);
}
void __fastcall RemoteDeadDetour(void* self, void* method) noexcept {
    g_remote_calls.fetch_add(1, std::memory_order_relaxed);
    // Count only: suppressing the death path leaves a frozen duplicate entity.
    if (g_remote_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_remote_orig)(self, method);
}
void __fastcall CheckLocalDetour(void* self, void* method) noexcept {
    g_check_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_check_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_check_orig)(self, method);
}
// OnStatusChange(EAliveSpHpChangeType, Int32): two 32-bit scalar arguments.
void __fastcall StatusChangeDetour(void* self, std::int32_t kind, std::int32_t value,
    void* method) noexcept {
    g_status_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        g_status_hit.store(IsGuarded(reinterpret_cast<std::uintptr_t>(self)) ? 1 : 0,
            std::memory_order_relaxed);
    } catch (...) {}
    if (g_status_orig)
        reinterpret_cast<void(__fastcall*)(void*, std::int32_t, std::int32_t, void*)>(
            g_status_orig)(self, kind, value, method);
}
void __fastcall MainDeadDetour(void* self, void* method) noexcept {
    g_main_calls.fetch_add(1, std::memory_order_relaxed);
    try {
        const auto hit = IsGuarded(reinterpret_cast<std::uintptr_t>(self));
        g_main_hit.store(hit ? 1 : 0, std::memory_order_relaxed);
        // Restored to match a326dff (04:31 success): AliveStateNetwork's local
        // death entry is the "cannot die" gate the plugin previously had.
        if (hit) return;
    } catch (...) {}
    if (g_main_orig) reinterpret_cast<void(__fastcall*)(void*, void*)>(g_main_orig)(self, method);
}
void __fastcall DeadDetour(void* self, void* method) noexcept {
    g_dead_total.fetch_add(1, std::memory_order_relaxed);
    try {
        const auto hit = IsGuarded(reinterpret_cast<std::uintptr_t>(self));
        g_last_dead_self.store(reinterpret_cast<std::uintptr_t>(self), std::memory_order_relaxed);
        g_last_dead_hit.store(hit ? 1 : 0, std::memory_order_relaxed);
        // See MainDeadDetour (restored from a326dff).
        if (hit) {
            // Remember which boss this was: ShouldBlockRemoval only keeps a
            // death-suppressed boss in the world (see the comment there).
            std::int32_t id = 0;
            {
                std::scoped_lock guard(g_guard_mutex);
                const auto it = g_guard_entities.find(
                    reinterpret_cast<std::uintptr_t>(self));
                if (it != g_guard_entities.end()) id = it->second;
            }
            if (id > 0) NoteDeathSuppressed(id);
            return;
        }
    } catch (...) {}
    if (g_dead_orig)
        reinterpret_cast<void(__fastcall*)(void*, void*)>(g_dead_orig)(self, method);
}
CabbirdStatusV1 CABBIRD_CALL InstallDeathHook(void*, const CabbirdIl2CppApiV2*) noexcept {
    try {
        if (!g_meta || !g_hook) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const CabbirdUnityMethodRequestV1 req{sizeof(req), CABBIRD_UNITY_METHOD_V1_INSTANCE,
            StringView("GameAssembly.dll"),
            StringView("Lens.Gameplay.Modules.BigWorld.Service.AliveStateNetwork"),
            StringView("Dead"), StringView("System.Void"), nullptr, 0};
        CabbirdUnityMethodResultV1 res{sizeof(res)};
        const auto st = g_meta->resolve_method(g_meta->user, &req, &res);
        if (!Succeeded(st) || !res.address) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        CabbirdHookRequestV1 hr{sizeof(hr), CABBIRD_HOOK_V1_FUNCTION, res.address,
            reinterpret_cast<void*>(&DeadDetour), StringView("keep-one-hp.dead")};
        const auto created = g_hook->create(g_hook->user, &hr, &g_dead_orig, &g_dead_handle);
        if (Succeeded(created)) g_hook_installed.store(true);
        // Same class, second death entry: MainControlDead. Measured Dead hit=1 but the
        // boss still died, so one of the other entries must be the real path.
        const CabbirdUnityMethodRequestV1 req2{sizeof(req2), CABBIRD_UNITY_METHOD_V1_INSTANCE,
            StringView("GameAssembly.dll"),
            StringView("Lens.Gameplay.Modules.BigWorld.Service.AliveStateNetwork"),
            StringView("MainControlDead"), StringView("System.Void"), nullptr, 0};
        CabbirdUnityMethodResultV1 res2{sizeof(res2)};
        if (Succeeded(g_meta->resolve_method(g_meta->user, &req2, &res2)) && res2.address) {
            CabbirdHookRequestV1 hr2{sizeof(hr2), CABBIRD_HOOK_V1_FUNCTION, res2.address,
                reinterpret_cast<void*>(&MainDeadDetour), StringView("keep-one-hp.maindead")};
            static_cast<void>(g_hook->create(g_hook->user, &hr2, &g_main_orig, &g_main_handle));
        }
        const auto hookVoid = [&](const char* name, void* detour, std::uintptr_t& orig,
                                  CabbirdGenerationHandleV1& handle) {
            const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_INSTANCE,
                StringView("GameAssembly.dll"),
                StringView("Lens.Gameplay.Modules.BigWorld.Service.AliveStateNetwork"),
                StringView(name), StringView("System.Void"), nullptr, 0};
            CabbirdUnityMethodResultV1 rs{sizeof(rs)};
            if (Succeeded(g_meta->resolve_method(g_meta->user, &rq, &rs)) && rs.address) {
                CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                    detour, StringView(name)};
                static_cast<void>(g_hook->create(g_hook->user, &rq2, &orig, &handle));
            }
        };
        hookVoid("RemoteEntityDead", reinterpret_cast<void*>(&RemoteDeadDetour),
            g_remote_orig, g_remote_handle);
        hookVoid("CheckLocalLiveState", reinterpret_cast<void*>(&CheckLocalDetour),
            g_check_orig, g_check_handle);
        {
            const CabbirdStringViewV1 statusArgs[] = {
                StringView("Lens.Gameplay.Modules.BigWorld.EAliveSpHpChangeType"),
                StringView("System.Int32")};
            const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_INSTANCE,
                StringView("GameAssembly.dll"),
                StringView("Lens.Gameplay.Modules.BigWorld.Service.AliveStateNetwork"),
                StringView("OnStatusChange"), StringView("System.Void"), statusArgs, 2};
            CabbirdUnityMethodResultV1 rs{sizeof(rs)};
            if (Succeeded(g_meta->resolve_method(g_meta->user, &rq, &rs)) && rs.address) {
                CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                    reinterpret_cast<void*>(&StatusChangeDetour), StringView("OnStatusChange")};
                static_cast<void>(g_hook->create(g_hook->user, &rq2, &g_status_orig, &g_status_handle));
            }
        }
        {
            const CabbirdStringViewV1 emArgs[] = {
                StringView("System.Int32"), StringView("System.Boolean")};
            const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_STATIC,
                StringView("GameAssembly.dll"),
                StringView("Lens.Gameplay.Modules.BigWorld.EntityManager"),
                StringView("OnEntityDead"), StringView("System.Void"), emArgs, 2};
            CabbirdUnityMethodResultV1 rs{sizeof(rs)};
            if (Succeeded(g_meta->resolve_method(g_meta->user, &rq, &rs)) && rs.address) {
                CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                    reinterpret_cast<void*>(&EmDeadDetour), StringView("OnEntityDead")};
                static_cast<void>(g_hook->create(g_hook->user, &rq2, &g_emdead_orig, &g_emdead_handle));
            }
        }
        // Network layer: stamp IsLockBlood on the damage records that become the
        // outbound HurtInfo packet for a target this plugin holds.
        {
            const CabbirdStringViewV1 dmgArgs[] = {
                StringView("Lens.Gameplay.Modules.BigWorld.DamageRecord"),
                StringView("Lens.Gameplay.Modules.BigWorld.EntityHandle"),
                StringView("System.Boolean")};
            const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_INSTANCE,
                StringView("GameAssembly.dll"), StringView("DamageService"),
                StringView("AddDamageData"), StringView("System.Void"), dmgArgs, 3};
            CabbirdUnityMethodResultV1 rs{sizeof(rs)};
            const auto damageStatus = g_meta->resolve_method(g_meta->user, &rq, &rs);
            if (g_core && g_core->log) {
                const auto message = "damage hook resolve code=" +
                    std::to_string(static_cast<int>(damageStatus.code)) +
                    " addr=" + std::to_string(rs.address);
                g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
            }
            if (Succeeded(damageStatus) && rs.address) {
                CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                    reinterpret_cast<void*>(&DamageDetour), StringView("keep-one-hp.damage")};
                const auto damageCreated =
                    g_hook->create(g_hook->user, &rq2, &g_dmg_orig, &g_dmg_handle);
                if (g_core && g_core->log) {
                    const auto message = "damage hook create code=" +
                        std::to_string(static_cast<int>(damageCreated.code)) +
                        " orig=" + std::to_string(g_dmg_orig);
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(message));
                }
            }
        }
        {
            const CabbirdStringViewV1 idArgs[] = {StringView("System.Int32")};
            const auto hookStatic = [&](const char* name, void* detour, std::uintptr_t& orig,
                                        CabbirdGenerationHandleV1& handle) {
                const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_STATIC,
                    StringView("GameAssembly.dll"),
                    StringView("Lens.Gameplay.Modules.BigWorld.EntityManager"),
                    StringView(name), StringView("System.Void"), idArgs, 1};
                CabbirdUnityMethodResultV1 rs{sizeof(rs)};
                const auto resolved = g_meta->resolve_method(g_meta->user, &rq, &rs);
                if (Succeeded(resolved) && rs.address) {
                    CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                        detour, StringView(name)};
                    const auto made = g_hook->create(g_hook->user, &rq2, &orig, &handle);
                    if (g_core && g_core->log) {
                        const auto message = std::string("removal hook ") + name +
                            " resolve=" + std::to_string(static_cast<int>(resolved.code)) +
                            " create=" + std::to_string(static_cast<int>(made.code));
                        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            StringView(message));
                    }
                } else if (g_core && g_core->log) {
                    const auto message = std::string("removal hook ") + name +
                        " resolve FAILED code=" + std::to_string(static_cast<int>(resolved.code));
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(message));
                }
            };
            hookStatic("RemoveEntityWithEntityId",
                reinterpret_cast<void*>(&RemoveEntityDetour), g_remove_orig, g_remove_handle);
            hookStatic("RemoveImmediateEntityWithEntityId",
                reinterpret_cast<void*>(&RemoveImmediateDetour), g_remove_now_orig,
                g_remove_now_handle);
        }
        // Static, reference-only ABI: safe. Earlier than AddDamageData.
        {
            const CabbirdStringViewV1 syncArgs[] = {
                StringView("Lens.Gameplay.Modules.BigWorld.DamageRecord"),
                StringView("Lens.Gameplay.Modules.BigWorld.EntityHandle"),
                StringView("System.Boolean")};
            const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_STATIC,
                StringView("GameAssembly.dll"), StringView("DamageService"),
                StringView("SyncHurt"), StringView("System.Void"), syncArgs, 3};
            CabbirdUnityMethodResultV1 rs{sizeof(rs)};
            const auto resolved = g_meta->resolve_method(g_meta->user, &rq, &rs);
            if (Succeeded(resolved) && rs.address) {
                CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                    reinterpret_cast<void*>(&SyncHurtDetour), StringView("SyncHurt")};
                const auto made = g_hook->create(g_hook->user, &rq2, &g_synchurt_orig,
                    &g_synchurt_handle);
                if (g_core && g_core->log) {
                    const auto message = std::string("synchurt hook resolve=") +
                        std::to_string(static_cast<int>(resolved.code)) +
                        " create=" + std::to_string(static_cast<int>(made.code));
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(message));
                }
            }
        }
        // Inbound channel: learn which message ids the server sends. A
        // server-driven death cannot be stopped locally, so this is the only
        // remaining lead.
        {
            const CabbirdStringViewV1 msgArgs[] = {
                StringView("Azur.Gameplay.Core.Net.INetMsg")};
            const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_INSTANCE,
                StringView("GameAssembly.dll"),
                StringView("Azur.Gameplay.Core.Net.MainChannel"),
                StringView("OnReceiveMsg"), StringView("System.Void"), msgArgs, 1};
            CabbirdUnityMethodResultV1 rs{sizeof(rs)};
            const auto resolved = g_meta->resolve_method(g_meta->user, &rq, &rs);
            if (Succeeded(resolved) && rs.address) {
                CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                    reinterpret_cast<void*>(&RecvDetour), StringView("OnReceiveMsg")};
                const auto made = g_hook->create(g_hook->user, &rq2, &g_recv_orig,
                    &g_recv_handle);
                if (g_core && g_core->log) {
                    const auto message = std::string("recv hook resolve=") +
                        std::to_string(static_cast<int>(resolved.code)) +
                        " create=" + std::to_string(static_cast<int>(made.code));
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(message));
                }
            }
        }
        // Entity-level death callbacks (no arguments, safe ABI).
        {
            const auto hookEntity = [&](const char* name, void* detour,
                                        std::uintptr_t& orig,
                                        CabbirdGenerationHandleV1& handle) {
                const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_INSTANCE,
                    StringView("GameAssembly.dll"),
                    StringView("Lens.Gameplay.Modules.BigWorld.AliveEntity"),
                    StringView(name), StringView("System.Void"), nullptr, 0};
                CabbirdUnityMethodResultV1 rs{sizeof(rs)};
                const auto resolved = g_meta->resolve_method(g_meta->user, &rq, &rs);
                if (Succeeded(resolved) && rs.address) {
                    CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                        detour, StringView(name)};
                    const auto made = g_hook->create(g_hook->user, &rq2, &orig, &handle);
                    if (g_core && g_core->log) {
                        const auto message = std::string("entity hook ") + name +
                            " resolve=" + std::to_string(static_cast<int>(resolved.code)) +
                            " create=" + std::to_string(static_cast<int>(made.code));
                        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            StringView(message));
                    }
                }
            };
            hookEntity("OnDead", reinterpret_cast<void*>(&OnDeadDetour),
                g_ondead_orig, g_ondead_handle);
            hookEntity("OnDying", reinterpret_cast<void*>(&OnDyingDetour),
                g_ondying_orig, g_ondying_handle);
        }
        // Outbound channel + BattleService queue (all reference/scalar ABI).
        {
            const auto report = [&](const char* name, std::uint32_t code,
                                    std::uint32_t created) {
                if (g_core && g_core->log) {
                    const auto message = std::string("out hook ") + name +
                        " resolve=" + std::to_string(static_cast<int>(code)) +
                        " create=" + std::to_string(static_cast<int>(created));
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(message));
                }
            };
            const CabbirdStringViewV1 sendArgs[] = {
                StringView("Azur.Gameplay.Core.Net.INetMsg")};
            const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_INSTANCE,
                StringView("GameAssembly.dll"),
                StringView("Azur.Gameplay.Core.Net.MainChannel"),
                StringView("Send"), StringView("System.Void"), sendArgs, 1};
            CabbirdUnityMethodResultV1 rs{sizeof(rs)};
            const auto sendStatus = g_meta->resolve_method(g_meta->user, &rq, &rs);
            if (Succeeded(sendStatus) && rs.address) {
                CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                    reinterpret_cast<void*>(&SendDetour), StringView("Send")};
                const auto made = g_hook->create(g_hook->user, &rq2, &g_send_orig,
                    &g_send_handle);
                report("Send", sendStatus.code, made.code);
            } else {
                report("Send", sendStatus.code, Status(CABBIRD_STATUS_V1_NOT_FOUND).code);
            }
            const CabbirdStringViewV1 hurtArgs[] = {
                StringView("Protocal.Cs.HurtInfo")};
            const CabbirdUnityMethodRequestV1 rq3{sizeof(rq3), CABBIRD_UNITY_METHOD_V1_STATIC,
                StringView("GameAssembly.dll"), StringView("BattleService"),
                StringView("AddHurtInfo"), StringView("System.Void"), hurtArgs, 1};
            CabbirdUnityMethodResultV1 rs3{sizeof(rs3)};
            const auto hurtStatus = g_meta->resolve_method(g_meta->user, &rq3, &rs3);
            if (Succeeded(hurtStatus) && rs3.address) {
                CabbirdHookRequestV1 rq4{sizeof(rq4), CABBIRD_HOOK_V1_FUNCTION, rs3.address,
                    reinterpret_cast<void*>(&AddHurtDetour), StringView("AddHurtInfo")};
                const auto made = g_hook->create(g_hook->user, &rq4, &g_addhurt_orig,
                    &g_addhurt_handle);
                report("AddHurtInfo", hurtStatus.code, made.code);
            } else {
                report("AddHurtInfo", hurtStatus.code, Status(CABBIRD_STATUS_V1_NOT_FOUND).code);
            }
            const CabbirdStringViewV1 biArgs[] = {StringView("System.Boolean")};
            const CabbirdUnityMethodRequestV1 rq5{sizeof(rq5), CABBIRD_UNITY_METHOD_V1_STATIC,
                StringView("GameAssembly.dll"), StringView("BattleService"),
                StringView("SendBattleInfoDatas"), StringView("System.Void"), biArgs, 1};
            CabbirdUnityMethodResultV1 rs5{sizeof(rs5)};
            const auto biStatus = g_meta->resolve_method(g_meta->user, &rq5, &rs5);
            if (Succeeded(biStatus) && rs5.address) {
                CabbirdHookRequestV1 rq6{sizeof(rq6), CABBIRD_HOOK_V1_FUNCTION, rs5.address,
                    reinterpret_cast<void*>(&SendBattleInfoDetour), StringView("SendBattleInfoDatas")};
                const auto made = g_hook->create(g_hook->user, &rq6, &g_sendbi_orig,
                    &g_sendbi_handle);
                report("SendBattleInfoDatas", biStatus.code, made.code);
            } else {
                report("SendBattleInfoDatas", biStatus.code,
                    Status(CABBIRD_STATUS_V1_NOT_FOUND).code);
            }
            const CabbirdStringViewV1 srvArgs[] = {
                StringView("Protocal.Cs.SCDamageInfo")};
            const CabbirdUnityMethodRequestV1 rq7{sizeof(rq7), CABBIRD_UNITY_METHOD_V1_INSTANCE,
                StringView("GameAssembly.dll"),
                StringView("Lens.Gameplay.Modules.BigWorld.Service.HitNetwork"),
                StringView("OnServerDamageInfoSync"), StringView("System.Void"), srvArgs, 1};
            CabbirdUnityMethodResultV1 rs7{sizeof(rs7)};
            const auto srvStatus = g_meta->resolve_method(g_meta->user, &rq7, &rs7);
            if (Succeeded(srvStatus) && rs7.address) {
                CabbirdHookRequestV1 rq8{sizeof(rq8), CABBIRD_HOOK_V1_FUNCTION, rs7.address,
                    reinterpret_cast<void*>(&ServerHurtDetour),
                    StringView("OnServerDamageInfoSync")};
                const auto made = g_hook->create(g_hook->user, &rq8, &g_srvhurt_orig,
                    &g_srvhurt_handle);
                report("OnServerDamageInfoSync", srvStatus.code, made.code);
            } else {
                report("OnServerDamageInfoSync", srvStatus.code,
                    Status(CABBIRD_STATUS_V1_NOT_FOUND).code);
            }
            const CabbirdStringViewV1 buffArgs[] = {
                StringView("Protocal.Cs.BufChgInfo")};
            const CabbirdUnityMethodRequestV1 rq9{sizeof(rq9), CABBIRD_UNITY_METHOD_V1_STATIC,
                StringView("GameAssembly.dll"), StringView("BattleService"),
                StringView("AddBuffInfo"), StringView("System.Void"), buffArgs, 1};
            CabbirdUnityMethodResultV1 rs9{sizeof(rs9)};
            const auto buffStatus = g_meta->resolve_method(g_meta->user, &rq9, &rs9);
            if (Succeeded(buffStatus) && rs9.address) {
                CabbirdHookRequestV1 rq10{sizeof(rq10), CABBIRD_HOOK_V1_FUNCTION, rs9.address,
                    reinterpret_cast<void*>(&AddBuffDetour), StringView("AddBuffInfo")};
                const auto made = g_hook->create(g_hook->user, &rq10, &g_addbuff_orig,
                    &g_addbuff_handle);
                report("AddBuffInfo", buffStatus.code, made.code);
            } else {
                report("AddBuffInfo", buffStatus.code, Status(CABBIRD_STATUS_V1_NOT_FOUND).code);
            }
            const CabbirdUnityMethodRequestV1 rq11{sizeof(rq11),
                CABBIRD_UNITY_METHOD_V1_INSTANCE, StringView("GameAssembly.dll"),
                StringView("Lens.Gameplay.Modules.BigWorld.BuffElement"),
                StringView("ExecuteInjectElements"), StringView("System.Void"), nullptr, 0};
            CabbirdUnityMethodResultV1 rs11{sizeof(rs11)};
            const auto injStatus = g_meta->resolve_method(g_meta->user, &rq11, &rs11);
            if (Succeeded(injStatus) && rs11.address) {
                CabbirdHookRequestV1 rq12{sizeof(rq12), CABBIRD_HOOK_V1_FUNCTION, rs11.address,
                    reinterpret_cast<void*>(&InjectExecDetour),
                    StringView("ExecuteInjectElements")};
                const auto made = g_hook->create(g_hook->user, &rq12, &g_injexec_orig,
                    &g_injexec_handle);
                report("ExecuteInjectElements", injStatus.code, made.code);
            } else {
                report("ExecuteInjectElements", injStatus.code,
                    Status(CABBIRD_STATUS_V1_NOT_FOUND).code);
            }
            // Probe-only for now: forwarding is exact (full 12-parameter layout),
            // so this records the real arguments the dumpling uses without
            // changing behaviour.
            const CabbirdStringViewV1 injArgs[] = {
                StringView("System.Int32"), StringView("System.Int32"),
                StringView("System.Int32"), StringView("System.Int32"),
                StringView("Lens.Gameplay.Modules.BigWorld.AddElementStruct"),
                StringView("CustomBattleVerifyInfo"),
                StringView("System.Collections.Generic.List<Protocal.Cs.AttributeEntry>"),
                StringView("System.Int32"),
                StringView("System.Collections.Generic.List<Protocal.Cs.BattleLinkNode>"),
                StringView("System.Int32"), StringView("System.UInt64"),
                StringView("System.Int32")};
            const CabbirdUnityMethodRequestV1 rq13{sizeof(rq13), CABBIRD_UNITY_METHOD_V1_STATIC,
                StringView("GameAssembly.dll"),
                StringView("Lens.Gameplay.Modules.BigWorld.AliveElementSystem"),
                StringView("InjectElement"), StringView("System.Void"), injArgs, 12};
            CabbirdUnityMethodResultV1 rs13{sizeof(rs13)};
            const auto injectStatus = g_meta->resolve_method(g_meta->user, &rq13, &rs13);
            if (Succeeded(injectStatus) && rs13.address) {
                CabbirdHookRequestV1 rq14{sizeof(rq14), CABBIRD_HOOK_V1_FUNCTION, rs13.address,
                    reinterpret_cast<void*>(&InjectDetour), StringView("InjectElement")};
                const auto made = g_hook->create(g_hook->user, &rq14, &g_inject_orig,
                    &g_inject_handle);
                report("InjectElement", injectStatus.code, made.code);
            } else {
                report("InjectElement", injectStatus.code,
                    Status(CABBIRD_STATUS_V1_NOT_FOUND).code);
            }
        }
        // Element creation chain probes (see the comment block above LockHpDetour).
        {
            const auto report2 = [&](const char* name, std::uint32_t code,
                                     std::uint32_t created) {
                if (g_core && g_core->log) {
                    const auto message = std::string("elem hook ") + name +
                        " resolve=" + std::to_string(static_cast<int>(code)) +
                        " create=" + std::to_string(static_cast<int>(created));
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(message));
                }
            };
            const auto hookOn = [&](const char* type, const char* name, const char* result,
                                    std::initializer_list<const char*> args, bool is_static,
                                    void* detour, std::uintptr_t& orig,
                                    CabbirdGenerationHandleV1& handle) {
                std::vector<CabbirdStringViewV1> views;
                for (const char* a : args) views.push_back(StringView(a));
                CabbirdUnityMethodRequestV1 rq{sizeof(rq),
                    is_static ? CABBIRD_UNITY_METHOD_V1_STATIC : CABBIRD_UNITY_METHOD_V1_INSTANCE,
                    StringView("GameAssembly.dll"), StringView(type), StringView(name),
                    StringView(result),
                    views.empty() ? nullptr : views.data(),
                    static_cast<std::uint32_t>(views.size())};
                CabbirdUnityMethodResultV1 rs{sizeof(rs)};
                const auto resolved = g_meta->resolve_method(g_meta->user, &rq, &rs);
                if (Succeeded(resolved) && rs.address) {
                    CabbirdHookRequestV1 hr{sizeof(hr), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                        detour, StringView(name)};
                    const auto made = g_hook->create(g_hook->user, &hr, &orig, &handle);
                    report2(name, resolved.code, made.code);
                } else {
                    report2(name, resolved.code, Status(CABBIRD_STATUS_V1_NOT_FOUND).code);
                }
            };
            hookOn("Lens.Gameplay.Modules.BigWorld.LockHpElement", "LockHp", "System.UInt64",
                {"System.Int32", "System.Int32", "System.Int32", "System.Boolean"}, true,
                reinterpret_cast<void*>(&LockHpDetour), g_lockhp_orig, g_lockhp_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.LockHpElement", "Execute", "System.Void",
                {}, false, reinterpret_cast<void*>(&LockExecDetour), g_lockexec_orig,
                g_lockexec_handle);
            // The game DOES remove a target lock on its own (user 06:28: leaving
            // combat drops it). These two hooks capture that exact call so the
            // plugin can reuse it instead of guessing at FreeElementByConfigID.
            hookOn("Lens.Gameplay.Modules.BigWorld.AliveElementSystem", "ClearElement",
                "System.Void", {"Lens.Gameplay.Modules.BigWorld.IElement"}, false,
                reinterpret_cast<void*>(&ClearElementDetour), g_clearelem_orig,
                g_clearelem_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.LockHpElement", "OnReset_Internal",
                "System.Void", {}, false,
                reinterpret_cast<void*>(&LockResetDetour), g_lockreset_orig,
                g_lockreset_handle);
            // ParseChild(UObjectId) is DISABLED: it is the only hook here that
            // takes a structure by value, and the 07:05:11 crash happened during
            // dumpling use + combat, i.e. the only moment it could be called.
            // The ConfigObject overload below covers the same code path and takes
            // a plain reference, so nothing is lost by dropping this one.
            hookOn("Lens.Gameplay.Modules.BigWorld.BaseElement", "ParseChild",
                "Lens.Gameplay.Modules.BigWorld.IElement", {"Azur.Core.MMap.ConfigObject"},
                false, reinterpret_cast<void*>(&ParseChildConfigDetour), g_parsec_orig,
                g_parsec_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.BaseElement", "SetChildElement", "System.Void",
                {"Lens.Gameplay.Modules.BigWorld.IElement"}, false,
                reinterpret_cast<void*>(&SetChildDetour), g_setchild_orig, g_setchild_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.BaseElement", "OnSycServerElementData",
                "System.Void", {"Protocal.Cs.SCElementDataSync"}, false,
                reinterpret_cast<void*>(&ElemSyncDetour), g_elemsync_orig, g_elemsync_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.MultipleHpInfoHandler", "OnHpIndexChange",
                "System.Void",
                {"Lens.Gameplay.Modules.BigWorld.AliveProperty", "System.Int32",
                 "System.Int32", "Protocal.Cs.ObjBattlePhaseInfo"}, false,
                reinterpret_cast<void*>(&HpIndexChange1Detour), g_hpidx1_orig, g_hpidx1_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.MultipleHpInfoHandlerUtility",
                "OnHpIndexChange",
                "System.Void",
                {"Lens.Gameplay.Modules.BigWorld.AliveData", "System.Int32"}, true,
                reinterpret_cast<void*>(&HpIndexChange2Detour), g_hpidx2_orig, g_hpidx2_handle);
            // The single HP writer: clamps every source (damage, server phase
            // packet, death path) to the 9 % floor. See SetHpDetour.
            hookOn("Lens.Gameplay.Modules.BigWorld.AliveProperty", "SetHp",
                "System.Void", {"System.Single", "System.Boolean"}, false,
                reinterpret_cast<void*>(&SetHpDetour), g_sethp_orig, g_sethp_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.MultipleHpInfoHandlerUtility",
                "CheckMultipleHpByServerData", "System.Void",
                {"Lens.Gameplay.Modules.BigWorld.AliveData",
                 "Protocal.Cs.ObjBattlePhaseInfo"}, true,
                reinterpret_cast<void*>(&CheckMultipleHpDetour), g_checkhp_orig,
                g_checkhp_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.ChangePropertyElement",
                "OnExecuteElement", "System.Void",
                {"Lens.Gameplay.Modules.BigWorld.ChangePropertyInfo", "System.Single&",
                 "System.Single&", "System.Int32"}, false,
                reinterpret_cast<void*>(&ChangePropExecDetour), g_cpexec_orig,
                g_cpexec_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.ChangePropertyElement",
                "OnElementReset", "System.Void",
                {"Lens.Gameplay.Modules.BigWorld.ChangePropertyInfo", "System.Single&"},
                false, reinterpret_cast<void*>(&ChangePropResetDetour), g_cpreset_orig,
                g_cpreset_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.EntityManager", "TriggerDead", "System.Void",
                {"System.Int32"}, true, reinterpret_cast<void*>(&TriggerDeadDetour),
                g_triggerdead_orig, g_triggerdead_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.EntityManager", "RemoveBattleField",
                "System.Void", {"System.Int32"}, true,
                reinterpret_cast<void*>(&RemoveBattleFieldDetour), g_removebf_orig,
                g_removebf_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.EntityManager", "RemoveEntityInternal",
                "System.Void", {"System.Int32"}, true,
                reinterpret_cast<void*>(&RemoveInternalDetour), g_removeinternal_orig,
                g_removeinternal_handle);
            hookOn("Lens.Gameplay.Modules.BigWorld.AliveEntity", "WaitDelete", "System.Void",
                {}, false, reinterpret_cast<void*>(&WaitDeleteDetour), g_waitdelete_orig,
                g_waitdelete_handle);
        }
        // Server per-phase HP write (reference-only ABI, safe).
        {
            const CabbirdStringViewV1 phaseArgs[] = {
                StringView("Lens.Gameplay.Modules.BigWorld.AliveProperty"),
                StringView("Protocal.Cs.ObjBattlePhaseInfo")};
            const CabbirdUnityMethodRequestV1 rq{sizeof(rq), CABBIRD_UNITY_METHOD_V1_INSTANCE,
                StringView("GameAssembly.dll"),
                StringView("Lens.Gameplay.Modules.BigWorld.MultipleHpInfoHandler"),
                StringView("ApplyServerPhaseHp"), StringView("System.Void"), phaseArgs, 2};
            CabbirdUnityMethodResultV1 rs{sizeof(rs)};
            const auto resolved = g_meta->resolve_method(g_meta->user, &rq, &rs);
            if (Succeeded(resolved) && rs.address) {
                CabbirdHookRequestV1 rq2{sizeof(rq2), CABBIRD_HOOK_V1_FUNCTION, rs.address,
                    reinterpret_cast<void*>(&PhaseHpDetour), StringView("ApplyServerPhaseHp")};
                const auto made = g_hook->create(g_hook->user, &rq2, &g_phase_orig,
                    &g_phase_handle);
                if (g_core && g_core->log) {
                    const auto message = std::string("phase hp hook resolve=") +
                        std::to_string(static_cast<int>(resolved.code)) +
                        " create=" + std::to_string(static_cast<int>(made.code));
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(message));
                }
            }
        }
        return created;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

// Locks every live hostile monster that passes the filters at its family floor,
// and releases locks whose target left, changed identity, or no longer qualifies.
// Applies the friend-dumpling buff to the local player.
//
// Measured 07:05: the dumpling reaches AliveElementSystem.InjectElement with
// (configId = 300000, 0, target, target, ...). Calling the same method with the
// same parameters reproduces the buff without touching any HP value, which is
// what actually kept the world boss at 1 %.
//
// The two value-type arguments come from the game itself:
//   * captured bytes, when a real dumpling has been observed this session
//   * otherwise AddElementStruct.DEFAULT / CustomBattleVerifyInfo.s_null
// Both are static fields, read with il2cpp_field_static_get_value, so nothing is
// hand-assembled.
std::string InjectDumplingBuff(Runtime& r) {
    try {
        // Global buff injection is OFF (kInjectGlobalBuff=false): protection is
        // now applied per target through the element lock, so the player never
        // carries 601500100 and a disabled category can never be re-locked by an
        // already-settled hit.
        if (!kInjectGlobalBuff && !kProbeDumplingChain)
            return "skip: global buff disabled";
        // Warm-up guard: see kInjectWarmup. The plugin records its start time on
        // first use so a reload also restarts the window.
        if (g_warmup_start == Clock::time_point{}) g_warmup_start = Clock::now();
        if (Clock::now() - g_warmup_start < kInjectWarmup) return "skip: warmup";
        auto* elementSystem = r.Class("Lens.Gameplay.Modules.BigWorld.AliveElementSystem");
        auto* elementClass = r.Class("Lens.Gameplay.Modules.BigWorld.AddElementStruct");
        auto* verifyClass = r.Class("CustomBattleVerifyInfo");
        if (!elementSystem || !elementClass || !verifyClass) return "classes missing";

        auto* playerHandle = r.Invoke(r.Method(kManager, "get_MainPlayer", kHandle, {}, true));
        auto* playerData = DataOf(r, playerHandle);
        if (!playerData) return "no main player";
        const auto playerId = Get<std::int32_t>(r, playerData, "entityId", kInt);
        if (playerId <= 0) return "bad player id";
        // Never stack: if the player already carries any BuffElement (a real
        // dumpling, or a previous injection), leave it alone. Measured 07:15:
        // re-injecting every 20 s while a real dumpling was active made the
        // boss's element count jump 12 -> 18 in one second and the game crashed.
        // Only the dumpling buff (elementConfigId 300000) may block us. The
        // player permanently carries other BuffElements, so "any BuffElement"
        // made this guard skip every single time (measured 07:18-07:19).
        std::int32_t shared{};
        std::int32_t real_dumplings{};
        // uid of every 300000 the player already carries. The player can carry a
        // permanent 300000 (equipment/skill element), so "the last 300000 in the
        // list" is not necessarily the one this plugin injects -- taking that one
        // would make the uid probe in InjectExecDetour meaningless.
        std::vector<std::uint64_t> before_uids;
        std::int32_t dumpling_buffs{};
        std::string config_list;
        try {
            if (auto* existing = ElementPropertyOf(r, playerData)) {
                auto* list = r.Invoke(
                    r.Method(ClassOf(r, existing), "get_existElements", "@ref"), existing);
                for (auto* el : r.Items(list, 256)) {
                    ++shared;
                    try {
                        const auto cid = r.Value<std::int32_t>(r.Invoke(
                            r.Method(ClassOf(r, el), "get_elementConfigId", kInt), el));
                        if (cid == 300000) ++dumpling_buffs;
                        // The REAL 友爱团子 is not 300000: eating one at 10:45:27
                        // put 601500100 / 601500103 on the player for ~25 s
                        // (10:45:26-10:45:51) and nothing else changed. 300000 was
                        // only ever this plugin's own injection. While a real
                        // dumpling is up, do not stack on top of it.
                        if (cid == 601500100 || cid == 601500103) ++real_dumplings;
                        if (cid == 300000) {
                            try {
                                const auto before_uid = r.Value<std::uint64_t>(r.Invoke(
                                    r.Method(ClassOf(r, el), "get_uniqueId",
                                        "System.UInt64"), el));
                                if (before_uid != 0) before_uids.push_back(before_uid);
                            } catch (...) {}
                        }
                        if (config_list.size() < 120) {
                            auto uid = std::uint64_t{};
                            try {
                                uid = r.Value<std::uint64_t>(r.Invoke(
                                    r.Method(ClassOf(r, el), "get_uniqueId", "System.UInt64"), el));
                            } catch (...) {}
                            config_list += std::to_string(cid) + "@" +
                                std::to_string(uid) + ",";
                        }
                    } catch (...) {}
                }
            }
        } catch (...) {}
        // Do NOT skip on "300000 already present": measured 07:57 the player
        // permanently carries elements 300000 / 300002 / 300004 (equipment or
        // skill elements), so that test was always true and blocked every
        // injection. The dumpling most likely stacks a LAYER on the existing
        // 300000 element instead of creating a new one; the captured
        // AddElementStruct carries that layer in its first field.
        // Do NOT gate on the element count: an expired element stays in
        // existElements, so the count never drops back (measured 08:00: the
        // plugin logged "already layered (2)" for minutes after the buff ended
        // and the next boss was therefore unprotected). Re-application is driven
        // purely by the timer in LockPass; the total-element guard below is the
        // only safety net.
        (void)dumpling_buffs;
        // Now that 601500100/601500103 are OUR injection, the "real dumpling
        // present" guard would skip every pass after the first one.
        // Never re-inject while the buff is already on the player. Without this
        // the plugin re-added it every 5 s (measured 15:49, fresh uid each time),
        // which kept re-locking targets whose category switch was OFF.
        // NOTE: the enabled-target check and the release path run FIRST (below),
        // otherwise this early return would skip the release forever -- measured
        // 15:5x: buff stayed after leaving the boss and locked targets kept their
        // 600087 because this early return never reached the release block.
        // Release / skip decision MUST happen before any "already present" early
        // return, otherwise the buff is never dropped (measured 15:5x: after
        // leaving the boss the buff and every target's 600087 stayed forever).
        {
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now().time_since_epoch()).count();
            // TEST GATE (user 16:5x protocol): the buff exists ONLY while at
            // least one category switch is ON. With every switch OFF the player
            // carries nothing, which is what makes the BOSS baseline dump clean.
            const bool engaging_enabled =
                g_any_category_enabled.load(std::memory_order_relaxed);
            if (!engaging_enabled) {
                if (real_dumplings > 0) {
                    try {
                        auto* release = r.Method(elementSystem, "FreeElementByConfigID",
                            "System.Void", {"System.Int32", "System.Int32"}, true);
                        // Cleanup for a CLEAN BASELINE: strip every dumpling
                        // element, including the 601500103 remnant, so the
                        // player carries nothing while testing (user 3:0x:
                        // leftovers on the player pollute the BOSS baseline).
                        for (const auto config : {601500100, 601500103}) {
                            std::int32_t cfg_value = config;
                            std::int32_t who = playerId;
                            r.Invoke(release, nullptr, {&cfg_value, &who});
                        }
                        LogOnce((static_cast<std::uint64_t>(playerId) << 8) | 18,
                            "buff released: all category switches OFF");
                    } catch (...) {}
                }
                return "skip: all category switches OFF";
            }
        }
        if (real_dumplings > 0) {
            LogOnce(static_cast<std::uint64_t>(playerId) << 8 | 12,
                "real dumpling active (" + std::to_string(real_dumplings) +
                    " elements), injection skipped");
            return "skip: real dumpling active (" + std::to_string(real_dumplings) + ")";
        }
        if (shared > 48) return "skip: too many elements (" + std::to_string(shared) + ")";

        std::uint32_t align{};
        const auto elemSize = r.Api().il2cpp_class_value_size(elementClass, &align);
        const auto verifySize = r.Api().il2cpp_class_value_size(verifyClass, &align);
        if (elemSize == 0 || elemSize > 0x400) return "bad element size";

        std::vector<std::uint8_t> elem(static_cast<std::size_t>(elemSize), 0);
        std::vector<std::uint8_t> verify(verifySize > 0 ? verifySize : 1, 0);
        bool captured = false;
        std::int32_t captured_layer{-1};
        if (g_captured.load(std::memory_order_acquire)) {
            std::memcpy(elem.data(), g_captured_element,
                (std::min)(elem.size(), kElementStructBytes));
            if (verifySize > 0) {
                std::memcpy(verify.data(), g_captured_verify,
                    (std::min)(verify.size(), kVerifyStructBytes));
            }
            // The captured copy still carries the ORIGINAL element's uniqueID
            // and parentUniqueID. Replaying them verbatim makes the game treat
            // the new element as a duplicate of one that already existed, which
            // would explain why our injected buff never runs
            // ExecuteInjectElements (injExec did not grow, measured 07:31).
            // By-value layout: layer@0, isRemote@4, removeOnSwitchClient@5,
            // uniqueID@8, parentUniqueID@16. Zero both so the game assigns new
            // ones. NOTE: this is a layout-derived hypothesis, and it is logged
            // so the result can be checked against the element's actual uid.
            if (elem.size() >= 24) {
                std::memset(elem.data() + 8, 0, 16);
            }
            // Duration: the captured copy keeps whatever the real dumpling had
            // (~25 s), which means the buff expires and has to be re-injected.
            // Set it to a very long value instead so ONE injection lasts until we
            // remove it explicitly (user request 16:17: "改为该类型最长时间").
            // AddElementStruct.duration is a Single at by-value offset 0x60
            // (dump 0x70 minus the 0x10 value-type header).
            if (elem.size() >= 0x64) {
                const float long_duration = 1.0e9f;   // ~31 years, far below FLT_MAX
                std::memcpy(elem.data() + 0x60, &long_duration, sizeof(long_duration));
            }
            // Layer is the first field of the by-value struct; report it so the
            // log shows how many layers the dumpling actually applies.
            if (elem.size() >= 4) {
                std::int32_t layer{};
                std::memcpy(&layer, elem.data(), sizeof(layer));
                captured_layer = layer;
            }
            captured = true;
        } else {
            auto* elemField = r.Api().v1.il2cpp_class_get_field_from_name(elementClass, "DEFAULT");
            auto* verifyField = r.Api().v1.il2cpp_class_get_field_from_name(verifyClass, "s_null");
            if (!elemField || !verifyField) return "defaults missing";
            r.Api().v1.il2cpp_field_static_get_value(elemField, elem.data());
            if (verifySize > 0)
                r.Api().v1.il2cpp_field_static_get_value(verifyField, verify.data());
        }

        auto* method = r.Method(elementSystem, "InjectElement", "System.Void",
            {"System.Int32", "System.Int32", "System.Int32", "System.Int32",
             "Lens.Gameplay.Modules.BigWorld.AddElementStruct", "CustomBattleVerifyInfo",
             "System.Collections.Generic.List<Protocal.Cs.AttributeEntry>", "System.Int32",
             "System.Collections.Generic.List<Protocal.Cs.BattleLinkNode>", "System.Int32",
             "System.UInt64", "System.Int32"}, true);
        // 1:1 replication of the dumpling: inject the elements the game itself
        // puts on the player when a real 友爱团子 is eaten (measured 12:45:27:
        // 601500100 + 601500103, alive ~25 s). 300000 was our own shell -- it
        // ran ExecuteInjectElements but created no children (10:43), so it never
        // produced the 600087 lock.
        // TEST 2026-12-31 14:10 (user request, round 2): inject ONLY 601500100.
        // Round 1 result: 601500103 alone -> no buff icon, nothing locked, so 103
        // is not self-sufficient. Now the other half.
        static constexpr std::int32_t kDumplingIds[] = {601500100};
        // ---- per-category gate + buff release ------------------------------
        // The injected buff is GLOBAL: while it is on the player every attacked
        // target gets locked, so the category switches can only be honoured by
        // keeping the buff alive exactly while an ENABLED category is engaged
        // (the guard set is already filtered through PolicyFor/Wanted).
        // When nothing enabled is around for 3 s the buff is freed through the
        // game's own AliveElementSystem.FreeElementByConfigID, so a disabled
        // category (e.g. 普通奇波 with its switch off) stops being protected
        // instead of waiting for the ~25 s natural expiry.
        {
            std::int32_t enabled_targets = 0;
            {
                std::scoped_lock guard(g_guard_mutex);
                enabled_targets = static_cast<std::int32_t>(g_guard_networks.size());
            }
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now().time_since_epoch()).count();
            if (enabled_targets > 0) g_last_enabled_ms.store(now_ms);
            if (enabled_targets == 0) {
                const auto idle_ms = now_ms - g_last_enabled_ms.load();
                if (real_dumplings > 0 && idle_ms > 3000) {
                    try {
                        auto* release = r.Method(elementSystem, "FreeElementByConfigID",
                            "System.Void", {"System.Int32", "System.Int32"}, true);
                        std::int32_t config = kDumplingIds[0];
                        std::int32_t who = playerId;
                        r.Invoke(release, nullptr, {&config, &who});
                        LogOnce((static_cast<std::uint64_t>(playerId) << 8) | 18,
                            "buff released: no enabled target");
                    } catch (...) {}
                }
                return "skip: no enabled target";
            }
        }
        std::int32_t zero = 0;
        std::int32_t target = playerId;
        std::uint64_t g = 0;
        std::string injected_ids;
        for (const auto configId : kDumplingIds) {
            void* args[12] = {const_cast<std::int32_t*>(&configId), &zero, &target, &target,
                              elem.data(), verify.data(), nullptr, &zero, nullptr, &zero,
                              &g, &zero};
            const std::span<void* const> argsSpan(args, 12);
            // Marks the synchronous create+ExecuteInjectElements that happens
            // inside this call, so InjectExecDetour can recognise it as ours
            // even though the uid cannot be read back until the call returns.
            g_inject_in_flight.store(true, std::memory_order_relaxed);
            try {
                r.Invoke(method, nullptr, argsSpan);
            } catch (...) {
                g_inject_in_flight.store(false, std::memory_order_relaxed);
                throw;
            }
            g_inject_in_flight.store(false, std::memory_order_relaxed);
            injected_ids += std::to_string(configId) + ",";
        }
        // Verify the buff really landed on the player: count the elements the
        // player carries and how many of them are BuffElement.
        std::int32_t element_total = -1;
        std::int32_t buff_total = -1;
        std::string after_list;
        try {
            if (auto* elements = ElementPropertyOf(r, playerData)) {
                auto* list = r.Invoke(r.Method(ClassOf(r, elements), "get_existElements", "@ref"),
                    elements);
                element_total = 0;
                buff_total = 0;
                for (auto* el : r.Items(list, 256)) {
                    ++element_total;
                    try {
                        const auto name = r.View().TypeName(
                            r.Api().v1.il2cpp_class_get_type(ClassOf(r, el)));
                        if (name.find("BuffElement") != std::string::npos) ++buff_total;
                        // Read the id/uid for EVERY element: the list is ordered by
                        // insertion, so the 300000 we just injected sits at the end,
                        // far past the log's character budget (measured 10:39, a
                        // size-capped read left ourUid at 0 forever).
                        const auto cid = r.Value<std::int32_t>(r.Invoke(
                            r.Method(ClassOf(r, el), "get_elementConfigId", kInt), el));
                        const auto uid = r.Value<std::uint64_t>(r.Invoke(
                            r.Method(ClassOf(r, el), "get_uniqueId", "System.UInt64"), el));
                        // Remember the uid the game gave to the element we just
                        // injected: InjectExecDetour matches it to prove the buff
                        // really executes (see the probe comment there).
                        // Only a uid that was NOT there before injection can be
                        // ours; a permanent 300000 must not be mistaken for it.
                        const bool is_new = cid == 300000 && uid != 0 &&
                            std::find(before_uids.begin(), before_uids.end(), uid) ==
                                before_uids.end();
                        if (is_new)
                            g_our_element_uid.store(uid, std::memory_order_relaxed);
                        if (is_new) NoteOurUid(uid);
                        if (after_list.size() < 160 || is_new)
                            after_list += std::to_string(cid) + "@" + std::to_string(uid) +
                                (is_new ? "*" : "") + ",";
                    } catch (...) {}
                }
            }
        } catch (...) {}
        return "ok 300000 -> " + std::to_string(playerId) +
            (captured ? " (captured)" : " (DEFAULT)") +
            " layer=" + std::to_string(captured_layer) +
            " elems=" + std::to_string(element_total) +
            " buffs=" + std::to_string(buff_total) +
            " ids=" + config_list + " after=" + after_list;
    } catch (const std::exception& error) {
        return std::string("failed: ") + error.what();
    } catch (...) {
        return "failed: unknown";
    }
}
CabbirdStatusV1 CABBIRD_CALL LockPass(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& request = *static_cast<PassRequest*>(raw);
    auto& state = *request.state;
    const auto settings = request.settings;
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &state.cache);
        ResolveEnums(r, state);
        g_any_category_enabled.store(
            settings.boss != 0 || settings.rare != 0 || settings.normal != 0,
            std::memory_order_relaxed);
        // Drain per-category release requests queued by the damage hook: the
        // buff is global, so a target whose category is switched OFF has to have
        // its lock element pulled off (600087 from the buff, 705283762 ours).
        {
            auto* elementSystem = r.Class("Lens.Gameplay.Modules.BigWorld.AliveElementSystem");
            if (elementSystem != nullptr) {
                auto* release = r.Method(elementSystem, "FreeElementByConfigID", "System.Void",
                    {"System.Int32", "System.Int32"}, true);
                for (std::uint32_t i = 0; i < kReleaseQueueSize; ++i) {
                    const auto id = g_release_queue[i].exchange(0, std::memory_order_relaxed);
                    if (id <= 0) continue;
                    try {
                        // 601500101 is the element this plugin actually attaches
                        // (601500101 only: we never attach another lock id).
                        // ids kept for cleanup of leftovers.
                        for (const auto config : {kTargetLockConfigId}) {
                            std::int32_t cfg = config;
                            std::int32_t who = id;
                            r.Invoke(release, nullptr, {&cfg, &who});
                        }
                        LogOnce((static_cast<std::uint64_t>(id) << 8) | 19,
                            "lock released (category disabled): entity=" + std::to_string(id));
                    } catch (...) {}
                }
            }
        }
        // Rebuild the guard set from scratch every pass. It used to only ever
        // grow, so after switching 普通奇波 off the stale entries kept making
        // "there is an enabled target" true and the buff was maintained forever
        // (measured 14:31 guards=12, 15:49 endless re-injection).
        {
            std::scoped_lock guard(g_guard_mutex);
            g_guard_networks.clear();
            g_guard_entities.clear();
            g_guard_count.store(0, std::memory_order_relaxed);
        }

std::map<std::int32_t, Held> live;
        g_pass_tick.fetch_add(1, std::memory_order_relaxed);
        bool boss_seen = false;
        // Challenge bosses (for example the KiBo duel) are NOT in
        // GetAllMonsters, so probe the dedicated accessor once per load.
        {
            static bool probed{};
            if (!probed) {
                probed = true;
                try {
                    auto* bossHandle = r.Invoke(r.Method(kManager, "GetKiBoBoss", kHandle, {}, true));
                    if (!bossHandle) {
                        LogOnce(1, "kiboss: none");
                    } else if (auto* bd = DataOf(r, bossHandle)) {
                        std::int32_t cfg{-1}, et{-1}, mt{-1}, camp{-1}, alive_state{-1};
                        try { cfg = Get<std::int32_t>(r, bd, "configId", kInt); } catch (...) {}
                        try { et = Get<std::int32_t>(r, bd, "entityType", kEntityType); } catch (...) {}
                        try { mt = Get<std::int32_t>(r, bd, "monsterType", kMonsterType); } catch (...) {}
                        try { camp = Get<std::int32_t>(r, bd, "campType", kCampType); } catch (...) {}
                        try { alive_state = Get<std::int32_t>(r, bd, "aliveState", kAliveState); } catch (...) {}
                        LogOnce(2, "kiboss: found cfg=" + std::to_string(cfg) +
                            " et=" + std::to_string(et) + " mt=" + std::to_string(mt) +
                            " camp=" + std::to_string(camp) +
                            " aliveState=" + std::to_string(alive_state) +
                            " inGetAllMonsters=unknown");
                    } else {
                        LogOnce(3, "kiboss: handle without data");
                    }
                } catch (...) {
                    LogOnce(4, "kiboss: query failed");
                }
            }
        }
        std::vector<Object*> handles;
        try {
            auto* list = r.Invoke(r.Method(kManager, "GetAllMonsters", kMonsters, {}, true));
            for (auto* h : r.Items(list)) handles.push_back(h);
        } catch (...) {}
        // GetAllMonsters does NOT include Kibo/pet entities, so rare species such
        // as 星云伊欧 (500220) / 绒心布里尼 (500313) never reached classification
        // (measured 05:06: the scan dump only ever showed 310xxx). Merge the Kibo
        // entity list as well and dedupe by entityId.
        try {
            auto* kibo = r.Invoke(r.Method(kManager, "GetKiBoEntityList", kMonsters, {}, true));
            std::int32_t kibo_total = 0;
            for (auto* h : r.Items(kibo)) {
                (void)h;
                ++kibo_total;
            }
            static_cast<void>(kibo_total);
            std::set<std::int32_t> known;
            for (auto* h : handles) {
                auto* dd = DataOf(r, h);
                if (!dd) continue;
                try { known.insert(Get<std::int32_t>(r, dd, "entityId", kInt)); } catch (...) {}
            }
            std::int32_t added = 0;
            for (auto* h : r.Items(kibo)) {
                auto* dd = DataOf(r, h);
                if (!dd) continue;
                std::int32_t id = 0;
                try { id = Get<std::int32_t>(r, dd, "entityId", kInt); } catch (...) {}
                if (id <= 0 || known.count(id) != 0) continue;
                handles.push_back(h);
                known.insert(id);
                ++added;
            }
            if (added > 0 && g_core && g_core->log) {
                g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                    StringView("kibo entities merged: " + std::to_string(added)));
            }
        } catch (...) {}
        // The KiBo duel boss is not part of GetAllMonsters: add it explicitly so
        // the same lock pass covers it too.
        try {
            auto* bossHandle = r.Invoke(r.Method(kManager, "GetKiBoBoss", kHandle, {}, true));
            if (bossHandle) {
                auto* bd = DataOf(r, bossHandle);
                const auto bid = bd ? Get<std::int32_t>(r, bd, "entityId", kInt) : 0;
                bool duplicate = false;
                if (bid > 0) {
                    for (auto* h : handles) {
                        auto* dd = DataOf(r, h);
                        if (dd && Get<std::int32_t>(r, dd, "entityId", kInt) == bid) {
                            duplicate = true;
                            break;
                        }
                    }
                }
                if (!duplicate) handles.push_back(bossHandle);
            }
        } catch (...) {}
        // How many handles the enumeration actually returned. Without this, "the
        // rare species never appears" is indistinguishable from "the list is
        // empty / shorter than expected".
        {
            const auto total = static_cast<std::uint32_t>(handles.size());
            if (total != g_last_handle_count) {
                g_last_handle_count = total;
                if (g_core && g_core->log) {
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView("scan: handle count=" + std::to_string(total)));
                }
            }
        }
        for (auto* handle : handles) {
            try {
                auto* data = DataOf(r, handle);
                if (!data) {
                    // Prove whether the list even contains the entity we are
                    // looking for: a handle that cannot be resolved is invisible
                    // in every later log (measured 05:21: 星云伊欧 never showed up,
                    // but the loop silently skipped unresolvable handles).
                    LogOnce(reinterpret_cast<std::uint64_t>(handle) << 8 | 26,
                        "scan: unresolvable handle=" + std::to_string(
                            reinterpret_cast<std::uintptr_t>(handle)));
                    continue;
                }
                // SCAN DUMP (temporary, 05:1x): print every handle that
                // GetAllMonsters returns, before any filter, so a species that
                // never reaches classification (星云伊欧) can be identified by its
                // real entityType/camp/configId instead of by guesswork.
                if (kScanDump) {
                    try {
                        const auto dump_id = Get<std::int32_t>(r, data, "entityId", kInt);
                        std::int32_t dump_cfg = -1, dump_mt = -1, dump_kind = -1,
                                     dump_camp = -1, dump_alive = -1;
                        try { dump_cfg = Get<std::int32_t>(r, data, "configId", kInt); } catch (...) {}
                        try { dump_kind = Get<std::int32_t>(r, data, "entityType", kEntityType); } catch (...) {}
                        try { dump_mt = Get<std::int32_t>(r, data, "monsterType", kMonsterType); } catch (...) {}
                        try { dump_camp = Get<std::int32_t>(r, data, "campType", kCampType); } catch (...) {}
                        try { dump_alive = Get<std::int32_t>(r, data, "aliveState", kAliveState); } catch (...) {}
                        LogOnce((static_cast<std::uint64_t>(dump_id) << 8) | 25,
                            "scan: entity=" + std::to_string(dump_id) +
                                " cfg=" + std::to_string(dump_cfg) +
                                " pet=" + std::to_string(PetIdOf(r, data)) +
                                " kind=" + std::to_string(dump_kind) +
                                " mt=" + std::to_string(dump_mt) +
                                " camp=" + std::to_string(dump_camp) +
                                " alive=" + std::to_string(dump_alive));
                    } catch (...) {}
                }
                const auto kind = Get<std::int32_t>(r, data, "entityType", kEntityType);
                // EMonsterType.BOSS targets are EEntityType.Monster in the wild, so the
                // entity-type filter must not reject them before the boss check.
                std::int32_t monster_type{};
                try { monster_type = Get<std::int32_t>(r, data, "monsterType", kMonsterType); } catch (...) {}
                const bool is_boss = monster_type == state.monster_boss;
                // Rare species (星云伊欧 500220, 绒心布里尼 500313) are passive
                // pets, so they must bypass the entity-kind and camp filters that
                // exist to keep our own / neutral NPCs out. GlobalExtermination
                // documents the same rule: "不按阵营过滤，避免漏掉被动奇波".
                std::int32_t early_cfg{-1};
                try { early_cfg = Get<std::int32_t>(r, data, "configId", kInt); } catch (...) {}
                const auto early_pet = PetIdOf(r, data);
                const bool rare_species = early_pet == 500220 || early_pet == 500313;
                const auto early_entity = Get<std::int32_t>(r, data, "entityId", kInt);
                if (!is_boss && !rare_species && state.kinds.count(kind) == 0) {
                    LogOnce((static_cast<std::uint64_t>(early_entity) << 8) | 23,
                        "targetFiltered: entity=" + std::to_string(early_entity) +
                            " cfg=" + std::to_string(early_cfg) +
                            " kind=" + std::to_string(kind) +
                            " reason=kind");
                    continue;
                }
                const auto camp = Get<std::int32_t>(r, data, "campType", kCampType);
                const auto alive_state = Get<std::int32_t>(r, data, "aliveState", kAliveState);
                if (is_boss) {
                    // Log bosses rejected by the filters once, with their config
                    // id. Without this a boss that is skipped looks identical to
                    // a boss that was never in the list.
                    const char* reason = nullptr;
                    if (state.camps.count(camp) == 0) reason = "camp";
                    else if (alive_state != state.alive) reason = "alive";
                    if (reason != nullptr) {
                        std::int32_t cfg{-1};
                        try { cfg = Get<std::int32_t>(r, data, "configId", kInt); } catch (...) {}
                        const auto entity = Get<std::int32_t>(r, data, "entityId", kInt);
                        LogOnce((static_cast<std::uint64_t>(entity) << 8) | 4,
                            "boss skipped: entity=" + std::to_string(entity) +
                            " cfg=" + std::to_string(cfg) +
                            " kind=" + std::to_string(kind) +
                            " mt=" + std::to_string(monster_type) +
                            " camp=" + std::to_string(camp) +
                            " aliveState=" + std::to_string(alive_state) +
                            " reason=" + reason);
                    }
                }
                if (state.camps.count(camp) == 0 && !rare_species) {
                    LogOnce((static_cast<std::uint64_t>(early_entity) << 8) | 24,
                        "targetFiltered: entity=" + std::to_string(early_entity) +
                            " cfg=" + std::to_string(early_cfg) +
                            " kind=" + std::to_string(kind) +
                            " camp=" + std::to_string(camp) +
                            " reason=camp");
                    continue;
                }
                if (alive_state != state.alive) continue;
                std::int32_t special{};
                try {
                    special = Get<std::int32_t>(r, data, "SpecialTypeParam", kSpecialType);
                } catch (...) {
                    // Without the variant value the target cannot be classified; skip
                    // it rather than locking something the user did not select.
                    continue;
                }
                auto category = CategoryOf(state, kind, special, monster_type);
                const auto signals = ReadVariantSignals(r, data);
                if (category == Category::Normal && LooksSpecial(signals))
                    category = Category::Special;
                // Species fallback (measured 04:35): the variant flags are not
                // readable on this build (read=0 for every target), yet the rare
                // species are identifiable by configId range. Ordinary chipos are
                // 310xxx, world bosses 4000xx, protected/rare species 500xxx
                // (星云伊欧 500220, 绒心布里尼 500313 per GlobalExtermination).
                std::int32_t target_cfg = -1;
                try { target_cfg = Get<std::int32_t>(r, data, "configId", kInt); } catch (...) {}
                const auto target_pet = PetIdOf(r, data);
                // The 500xxx range is NOT "rare": ordinary chipos are 500064 /
                // 500353 too (measured 05:24 once petId could be read). The
                // endangered species are a fixed list, exactly as
                // GlobalExtermination records them (boss_categories.json
                // "protected": [500220, 500313]).
                const bool rare_species_id = target_pet == 500220 || target_pet == 500313;
                if (category == Category::Normal && rare_species_id)
                    category = Category::Special;
                // One diagnostic line per target: shows every variant signal so a
                // 特殊奇波 test can be checked instead of guessed.
                {
                    try {
                        const auto entity_for_log = Get<std::int32_t>(r, data, "entityId", kInt);
                        if (entity_for_log > 0) {
                            const auto cfg = target_cfg;
                            LogOnce((static_cast<std::uint64_t>(entity_for_log) << 8) | 22,
                                std::string("targetSignals: entity=") +
                                    std::to_string(entity_for_log) +
                                    " cfg=" + std::to_string(cfg) +
                                    " petId=" + std::to_string(target_pet) +
                                    " specialParam=" + std::to_string(signals.special) +
                                    " read=" + (signals.special_read ? "1" : "0") +
                                    " isFlash=" + (signals.flash ? "1" : "0") +
                                    " colorfulId=" + std::to_string(signals.colorful) +
                                    " specialColor=" + std::to_string(signals.specialParam) +
                                    " => " + (category == Category::Special ? "Special"
                                            : category == Category::Boss ? "Boss" : "Normal"));
                        }
                    } catch (...) {}
                }
                if (category == Category::Boss) boss_seen = true;
                if (!Wanted(category, settings)) {
                    // Category switched OFF: pull the native lock off this target
                    // so it can be killed. Rate limited (every ~10th pass) because
                    // this loop runs every 20 ms and the API call is not free.
                    // One release request per pass. The pass cadence is the UI
                    // "刷新间隔" (default 300 ms), so this is ~3 calls/s per
                    // disabled target -- cheap, and the target stays unlocked
                    // instead of flickering back on.
                    try {
                        const auto skipped_id = Get<std::int32_t>(r, data, "entityId", kInt);
                        if (skipped_id > 0) {
                            // Release IMMEDIATELY: FreeElementByConfigID alone did not clear a
                            // target lock (06:10), so ReleaseTargetLock also drops the lock id.
                            ReleaseTargetLock(r, data, skipped_id);
                            LogOnce((static_cast<std::uint64_t>(skipped_id) << 8) | 19,
                                "lock released (category disabled): entity=" +
                                    std::to_string(skipped_id));
                        }
                    } catch (...) {}
                    continue;
                }
                const auto entity = Get<std::int32_t>(r, data, "entityId", kInt);
                if (entity <= 0 || EntityDead(r, entity)) continue;
                if (kProbeDumplingChain) DumpTargetElements(r, data, entity);
                const auto version = Get<std::int32_t>(r, data, "version", kInt);
                const auto now = Clock::now();
                auto found = state.held.find(entity);
                Held held{};
                if (found != state.held.end()) {
                    held = found->second;
                    if (held.version != version ||
                        held.category != static_cast<std::int32_t>(category)) {
                        ReleaseLock(r, data, held);
                        held = {};
                    }
                }
                if (found == state.held.end()) {
                    std::int32_t cfg{-1}, bars{-1};
                    try { cfg = Get<std::int32_t>(r, data, "configId", kInt); } catch (...) {}
                    try {
                        if (auto* p = AlivePropertyOf(r, data))
                            bars = Get<std::int32_t>(r, p, "hpCount", kInt);
                    } catch (...) {}
                    LogOnce((static_cast<std::uint64_t>(entity) << 8) | 2,
                        "target acquired: entity=" + std::to_string(entity) +
                        " cfg=" + std::to_string(cfg) +
                        " kind=" + std::to_string(kind) +
                        " mt=" + std::to_string(monster_type) +
                        " bars=" + std::to_string(bars) +
                        " cat=" + std::to_string(static_cast<int>(category)));
                    // Remember the config so the exit report can name the boss.
                    if (auto* slot = FindGuarded(static_cast<std::uintptr_t>(entity)))
                        slot->cfg.store(cfg, std::memory_order_relaxed);
                }
                auto* property = AlivePropertyOf(r, data);
                if (!property) continue;
                // ---- per-target lock: attach the game own lock element ----------
                // OPEN 保证 BOSS 保留约 1% 血量 => every enabled target carries
                // 601500101:LockHpElement (the element the game itself creates when
                // the dumpling buff is up). No player buff is injected any more, so
                // disabled categories are never locked.
                {
                    try {
                        auto* elementSystem = r.Class(
                            "Lens.Gameplay.Modules.BigWorld.AliveElementSystem");
                        if (elementSystem != nullptr) {
                            bool present = false;
                            try {
                                if (auto* elements = ElementPropertyOf(r, data)) {
                                    for (const char* getter :
                                         {"get_existElements", "get_injectedElements"}) {
                                        auto* list = r.Invoke(r.Method(ClassOf(r, elements),
                                            getter, "@ref"), elements);
                                        for (auto* el : r.Items(list, 64)) {
                                            const auto cfg = *reinterpret_cast<const std::int32_t*>(
                                                static_cast<const std::uint8_t*>(
                                                    static_cast<const void*>(el)) + 0xD8);
                                            if (cfg == kTargetLockConfigId) { present = true; break; }
                                        }
                                        if (present) break;
                                    }
                                }
                            } catch (...) {}
                            if (!present && InjectCooldownOk(entity)) {
                                auto* elementClass = r.Class(
                                    "Lens.Gameplay.Modules.BigWorld.AddElementStruct");
                                auto* verifyClass = r.Class("CustomBattleVerifyInfo");
                                if (elementClass != nullptr && verifyClass != nullptr) {
                                    std::uint32_t align{};
                                    const auto elemSize =
                                        r.Api().il2cpp_class_value_size(elementClass, &align);
                                    const auto verifySize =
                                        r.Api().il2cpp_class_value_size(verifyClass, &align);
                                    auto* elemField = r.Api().v1.il2cpp_class_get_field_from_name(
                                        elementClass, "DEFAULT");
                                    auto* verifyField = r.Api().v1.il2cpp_class_get_field_from_name(
                                        verifyClass, "s_null");
                                    if (elemField != nullptr && verifyField != nullptr &&
                                        elemSize > 0 && elemSize <= 0x400) {
                                        std::vector<std::uint8_t> elem(elemSize, 0);
                                        std::vector<std::uint8_t> verify(
                                            verifySize > 0 ? verifySize : 1, 0);
                                        r.Api().v1.il2cpp_field_static_get_value(
                                            elemField, elem.data());
                                        if (verifySize > 0)
                                            r.Api().v1.il2cpp_field_static_get_value(
                                                verifyField, verify.data());
                                        // DEFAULT.duration is 0, and a zero
                                        // duration makes the game reset the lock
                                        // immediately: measured 06:30, lockReset
                                        // fired every pass with a new lockId
                                        // (279, 280, 281...), i.e. the element was
                                        // re-created endlessly and never held.
                                        // duration is a Single at by-value 0x60
                                        // (dump 0x70 minus the 0x10 type header).
                                        if (elem.size() >= 0x64) {
                                            const float long_duration = 1.0e9f;
                                            std::memcpy(elem.data() + 0x60, &long_duration,
                                                sizeof(long_duration));
                                        }
                                        auto* inject = r.Method(elementSystem, "InjectElement",
                                            "System.Void",
                                            {"System.Int32", "System.Int32", "System.Int32",
                                             "System.Int32",
                                             "Lens.Gameplay.Modules.BigWorld.AddElementStruct",
                                             "CustomBattleVerifyInfo",
                                             "System.Collections.Generic.List<Protocal.Cs.AttributeEntry>",
                                             "System.Int32",
                                             "System.Collections.Generic.List<Protocal.Cs.BattleLinkNode>",
                                             "System.Int32", "System.UInt64", "System.Int32"},
                                            true);
                                        std::int32_t config = kTargetLockConfigId;
                                        std::int32_t zero = 0;
                                        std::int32_t who = entity;
                                        std::uint64_t g = 0;
                                        void* args[12] = {&config, &zero, &who, &who,
                                                          elem.data(), verify.data(), nullptr,
                                                          &zero, nullptr, &zero, &g, &zero};
                                        r.Invoke(inject, nullptr,
                                            std::span<void* const>(args, 12));
                                        LogOnce((static_cast<std::uint64_t>(entity) << 8) | 21,
                                            "targetLock applied: entity=" +
                                                std::to_string(entity) +
                                                " cfg=" + std::to_string(config));
                                    }
                                }
                            }
                            // Configure the element we just attached (or the one
                            // that was already there): the DEFAULT struct carries
                            // high=0, so without this it registers but never
                            // clamps. Only SetLockPercent + Execute are used --
                            // never create a second element (element accumulation
                            // is what crashed the game before).
                            try {
                                if (auto* elements2 = ElementPropertyOf(r, data)) {
                                    for (const char* getter :
                                         {"get_existElements", "get_injectedElements"}) {
                                        auto* list2 = r.Invoke(
                                            r.Method(ClassOf(r, elements2), getter, "@ref"),
                                            elements2);
                                        for (auto* el : r.Items(list2, 160)) {
                                            const auto name2 = r.View().TypeName(
                                                r.Api().v1.il2cpp_class_get_type(ClassOf(r, el)));
                                            if (name2.find("LockHpElement") == std::string::npos)
                                                continue;
                                            const auto cfg2 =
                                                *reinterpret_cast<const std::int32_t*>(
                                                    static_cast<const std::uint8_t*>(
                                                        static_cast<const void*>(el)) + 0xD8);
                                            if (cfg2 != kTargetLockConfigId) continue;
                                            std::int32_t low = FloorOf(category);
                                            std::int32_t high = kCeiling;
                                            bool lock_total = true;
                                            // Only touch the element when its
                                            // stored band differs: re-executing
                                            // every pass kept the game resetting
                                            // it (06:33: lockReset repeated for the
                                            // same lockId 256 ten times).
                                            const auto cur_low =
                                                *reinterpret_cast<const std::int32_t*>(
                                                    static_cast<const std::uint8_t*>(
                                                        static_cast<const void*>(el)) + 0x234);
                                            const auto cur_high =
                                                *reinterpret_cast<const std::int32_t*>(
                                                    static_cast<const std::uint8_t*>(
                                                        static_cast<const void*>(el)) + 0x238);
                                            if (cur_low == low && cur_high == high) continue;
                                            r.Invoke(r.Method(ClassOf(r, el), "SetLockPercent",
                                                "System.Void", {kInt, kInt, "System.Boolean"}),
                                                el, {&low, &high, &lock_total});
                                            r.Invoke(r.Method(ClassOf(r, el), "Execute",
                                                "System.Void"), el);
                                        }
                                    }
                                }
                            } catch (...) {}
                        }
                    } catch (...) {}
                }
                // The dumpling uses the total channel (total=true, lower=100) and
                // held a live monster at 1.0015% for the full 30 s buff, confirmed by
                // hook capture plus self->entity resolution. Use the same channel.
                const bool total = true;
                if (held.total != total) {
                    ReleaseLock(r, data, held);
                    held = {};
                }
                const auto index = Get<std::int32_t>(r, property, "hpIndex", kInt);
                // A phase change is when the server replaces HP; re-assert through the
                // element even though the local percentage can still read as locked.
                const bool force = held.index != index;
                held.entity = entity;
                held.version = version;
                held.category = static_cast<std::int32_t>(category);
                held.total = total;
                held.index = index;
                // Always re-assert: the dumpling does not skip passes. The interval
                // still bounds the work because LockPass itself runs on that cadence.
                // Native-lock mode: the injected 601500100 buff already makes the
                // game put its own LockHpElement (600087) on every attacked
                // target, so the plugin no longer creates a lock of its own.
                // Keeping our element would override the native percentage (we
                // used 100 = 1 %, the game uses 900 = 9 %) and is what produced
                // the bouncing bar. Per-category control is done by REMOVING the
                // native lock from targets whose switch is off (see the release
                // queue drained at the top of this function).
                if (false)   // never create extra elements: reuse the injected 601500101 only
                    EnsureLock(r, data, held, FloorOf(category), total, force, category);
                // A2 experiment: the lock only clamps ChangeHP, while phase HP is
                // written by SetHp from the server. Read the current bar and write the
                // floor back when it has gone below, so the death threshold is never
                // crossed locally. This is an experiment, not a proven mechanism.
                try {
                    const auto floor_percent = FloorOf(category);
                    const auto hp_now = Get<float>(r, property, "hp", "System.Single");
                    const auto max_now = Get<float>(r, property, "maxHp", "System.Single");
                    // Also recover from 0: with the death call blocked the entity can sit
                    // at 0 HP, and writing the floor back restores the 1% display.
                    // 1:1 dumpling chain: no HP write-back. The dumpling never
                    // restores HP; the bar simply stops because damage is
                    // clamped at settlement. Writing it back is what made the
                    // bar visibly bounce and masked the real damage.
                    if (kA2WriteBack && max_now > 0.f) {
                        const auto floor_value = max_now * floor_percent / 10000.0f;
                        // Record what this fight actually did, for the report
                        // printed when the boss leaves the world.
                        if (auto* slot = FindGuarded(
                                static_cast<std::uintptr_t>(held.entity))) {
                            const auto previous_min =
                                slot->min_hp.load(std::memory_order_relaxed);
                            if (previous_min < 0.0f || hp_now < previous_min)
                                slot->min_hp.store(hp_now, std::memory_order_relaxed);
                            if (hp_now <= floor_value * 1.02f)
                                slot->floor_ticks.fetch_add(1, std::memory_order_relaxed);
                            slot->bar_hp.store(hp_now, std::memory_order_relaxed);
                            slot->bar_floor.store(floor_value, std::memory_order_relaxed);
                        }
                        if (hp_now < floor_value) {
                            auto value = floor_value;
                            bool notify = true;
                            r.Invoke(r.Method(ClassOf(r, property), "SetHp", "System.Void",
                                {"System.Single", "System.Boolean"}), property, {&value, &notify});
                            if (!g_set_hp_logged.exchange(true) && g_core && g_core->log) {
                                g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                    StringView("A2: wrote hp back to floor for entity " +
                                        std::to_string(entity)));
                            }
                        }
                    }
                } catch (...) {}
                // Own HP sampling for bosses, so diagnosis never depends on the
                // DumplingChain probe (it tracks only one entity and may be
                // following something else -- happened at 08:47).
                if (category == Category::Boss) {
                    try {
                        std::scoped_lock guard(g_boss_hp_log_mutex);
                        const auto& last = g_boss_hp_log[entity];
                        if (last == Clock::time_point{} ||
                            now - last > std::chrono::milliseconds(500)) {
                            g_boss_hp_log[entity] = now;
                            const auto hp_cur = Get<float>(r, property, "hp", "System.Single");
                            float tot_cur = 0.f, tot_max = 0.f;
                            try {
                                tot_cur = Get<float>(r, property, "TotalHp", "System.Single");
                            } catch (...) { tot_cur = hp_cur; }
                            try {
                                tot_max = Get<float>(r, property, "totalMaxHp", "System.Single");
                            } catch (...) { tot_max = Get<float>(r, property, "maxHp", "System.Single"); }
                            std::int32_t lt{-1}, lb{-1}, idx_cur{-1};
                            try { lt = Get<std::int32_t>(r, property, "lockTotalHpPercent", kInt); } catch (...) {}
                            try { lb = Get<std::int32_t>(r, property, "lockHpPercent", kInt); } catch (...) {}
                            try { idx_cur = Get<std::int32_t>(r, property, "hpIndex", kInt); } catch (...) {}
                            if (g_core && g_core->log) {
                                char line[192]{};
                                std::snprintf(line, sizeof(line),
                                    "bosshp: entity=%d hp=%.0f/%.0f tot=%.0f/%.0f idx=%d lock=%d/%d",
                                    entity, hp_cur,
                                    Get<float>(r, property, "maxHp", "System.Single"),
                                    tot_cur, tot_max, idx_cur, lt, lb);
                                g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                                    StringView(line));
                            }
                        }
                    } catch (...) {}
                }
                held.asserted = now;
                live[entity] = held;
                // Register this target's AliveStateNetwork so ONLY it gets death
                // suppression; every other entity keeps the game's normal death.
                try {
                    auto* ent = r.Invoke(r.Method(ClassOf(r, handle), "get_entity", kEntity), handle);
                    if (ent) {
                        RegisterGuardedEntity(reinterpret_cast<std::uintptr_t>(ent), entity,
                            static_cast<std::int32_t>(category));
                        // Cache HP and the absolute floor for the packet-level
                        // guard in the damage hook.
                        try {
                            if (auto* prop = AlivePropertyOf(r, data)) {
                                // TOTAL hp, matching the game's own total lock
                                // (see UpdateGuardedHp).
                                float total_hp{};
                                float max_total_hp{};
                                try {
                                    total_hp = Get<float>(r, prop, "TotalHp", "System.Single");
                                } catch (...) {
                                    total_hp = Get<float>(r, prop, "hp", "System.Single");
                                }
                                try {
                                    max_total_hp =
                                        Get<float>(r, prop, "totalMaxHp", "System.Single");
                                } catch (...) {
                                    max_total_hp = Get<float>(r, prop, "maxHp", "System.Single");
                                }
                                const auto floor_hp = max_total_hp *
                                    static_cast<float>(FloorOf(category)) / 10000.0f;
                                std::int32_t bar_index{-1};
                                try { bar_index = Get<std::int32_t>(r, prop, "hpIndex", kInt); }
                                catch (...) {}
                                UpdateGuardedHp(reinterpret_cast<std::uintptr_t>(ent),
                                    reinterpret_cast<std::uintptr_t>(prop), total_hp, floor_hp,
                                    max_total_hp, bar_index);
                            }
                        } catch (...) {}
                        auto* net = r.Ref(ent, "<aliveStateNetwork>k__BackingField", "@ref");
                        if (net) {
                            std::scoped_lock guard(g_guard_mutex);
                            g_guard_networks.insert(reinterpret_cast<std::uintptr_t>(net));
                            g_guard_entities[reinterpret_cast<std::uintptr_t>(net)] = entity;
                            g_guard_count.store(static_cast<std::uint32_t>(g_guard_networks.size()));
                        }
                    }
                } catch (...) {}
            } catch (...) {
                // One malformed target must not drop the whole pass.
            }
        }

        // A target that left the monster list may still be alive -- an engaged boss
        // is the common case -- so its lock is carried over. The carry-over still
        // re-checks the category switches: turning a category off must release the
        // targets it already locked, including ones the manager stopped listing.
        std::vector<std::pair<Held, Object*>> stale;
        for (const auto& [entity, held] : state.held) {
            if (live.find(entity) != live.end()) continue;
            bool keep = false;
            Object* data = nullptr;
            std::int32_t category = held.category;
            try {
                auto id = entity;
                auto* handle = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true), nullptr, {&id});
                data = DataOf(r, handle);
                if (data != nullptr && EntityAlive(r, data, state.alive) && !EntityDead(r, entity)) {
                    const auto kind = Get<std::int32_t>(r, data, "entityType", kEntityType);
                    std::int32_t special = state.rarity.normal;
                    try { special = Get<std::int32_t>(r, data, "SpecialTypeParam", kSpecialType); } catch (...) {}
                    std::int32_t monster_type{};
                    try { monster_type = Get<std::int32_t>(r, data, "monsterType", kMonsterType); } catch (...) {}
                    category = static_cast<std::int32_t>(CategoryOf(state, kind, special, monster_type));
                    keep = state.kinds.count(kind) != 0 &&
                        Wanted(static_cast<Category>(category), settings);
                }
            } catch (...) {
                keep = false;
            }
            if (keep) {
                Held carried = held;
                try {
                    EnsureLock(r, data, carried, FloorOf(static_cast<Category>(category)),
                        carried.total, false, static_cast<Category>(category));
                } catch (...) {}
                live.emplace(entity, carried);
                continue;
            }
            stale.emplace_back(held, data);
        }
        // Replicate the friend dumpling while a boss is engaged: call the same
        // AliveElementSystem.InjectElement(300000, 0, target, target, ...) the
        // game itself calls (measured 07:05). Re-issued every 20 s so the buff
        // does not lapse mid-fight.
        // Route A (replicating the dumpling BUFF) is disabled: measured 07:32,
        // the injected buff sits on the player ("ok 300000 ... (captured)
        // buffs=1") but never injects a lock element into the target, and the
        // boss died at 6 % without reaching the floor. Route B (EnsureLock)
        // creates the LockHpElement directly on the boss instead.
        // Re-enabled to exercise the uniqueID fix: the injected copy no longer
        // reuses the original element's uniqueID/parentUniqueID, and the skip
        // guard still prevents stacking.
        constexpr bool kAutoInjectDumpling = true;
        // No boss needed: verifying whether the injected buff actually runs
        // (ExecuteInjectElements) must not depend on having fight attempts left.
        (void)boss_seen;
        if (kAutoInjectDumpling && settings.boss != 0) {
            static Clock::time_point next_inject{};
            const auto inject_now = Clock::now();
            if (inject_now >= next_inject) {
                // 5 s: the only run that actually held a world boss (08:00,
                // 巨刺凶鸟 399/39931) had been re-applied every ~3 s. With a
                // 25 s cadence the same boss died, and the log showed the buff
                // had NOT injected a LockHpElement into the target (EnsureLock
                // had to fall back to route B). Frequent re-application looks
                // required for the buff to inject into the current target.
                next_inject = inject_now + std::chrono::seconds(5);
                const auto note = InjectDumplingBuff(r);
                if (g_core && g_core->log) {
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView("dumpling: " + note));
                }
            }
        }
        for (auto& [held, data] : stale) {
            if (held.category == static_cast<std::int32_t>(Category::Boss)) {
                // One line per fight: enough to tell a new boss pass from fail
                // without digging through bosshp samples.
                if (auto* slot = FindGuarded(
                        static_cast<std::uintptr_t>(held.entity))) {
                    if (g_core && g_core->log) {
                        const auto report = "boss report: entity=" +
                            std::to_string(held.entity) +
                            " cfg=" + std::to_string(slot->cfg.load(std::memory_order_relaxed)) +
                            " minHp=" + std::to_string(static_cast<int>(
                                slot->min_hp.load(std::memory_order_relaxed))) +
                            " floorTicks=" + std::to_string(
                                slot->floor_ticks.load(std::memory_order_relaxed)) +
                            " deadCalls=" + std::to_string(g_dead_total.load()) +
                            " removalBlocked=" + std::to_string(g_remove_blocked.load()) +
                            (data ? " leftWithData" : " dataGone");
                        g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            StringView(report));
                    }
                }
                LogOnce((static_cast<std::uint64_t>(held.entity) << 8) | 3,
                    "boss lost: entity=" + std::to_string(held.entity) +
                    (data ? " (data present)" : " (data gone)"));
            }
            if (data) {
                try { ReleaseLock(r, data, held); } catch (...) {}
            }
        }
        state.held = std::move(live);
        g_locked.store(static_cast<std::uint32_t>(state.held.size()), std::memory_order_relaxed);
        g_failed.store(false, std::memory_order_relaxed);
        return Success();
    } catch (const std::exception& error) {
        g_failed.store(true, std::memory_order_relaxed);
        try { Publish("status.failed", "Lock pass failed: {0}", error.what()); } catch (...) {}
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        g_failed.store(true, std::memory_order_relaxed);
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// Drops the injected dumpling element from the main player. Called when the
// plugin is switched OFF, or when no enabled-category target is around, so a
// disabled category (e.g. 普通奇波 with its switch off) stops being protected
// instead of waiting for the buff's natural expiry.
CabbirdStatusV1 CABBIRD_CALL DropDumplingBuff(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& state = *static_cast<State*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &state.cache);
        auto* elementSystem = r.Class("Lens.Gameplay.Modules.BigWorld.AliveElementSystem");
        if (elementSystem == nullptr) return Status(CABBIRD_STATUS_V1_NOT_FOUND);
        auto* playerHandle = r.Invoke(r.Method(kManager, "get_MainPlayer", kHandle, {}, true));
        auto* playerData = DataOf(r, playerHandle);
        if (playerData == nullptr) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto playerId = Get<std::int32_t>(r, playerData, "entityId", kInt);
        if (playerId <= 0) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        auto* release = r.Method(elementSystem, "FreeElementByConfigID", "System.Void",
            {"System.Int32", "System.Int32"}, true);
        // Only 601500100 is injected by this plugin (601500103 is not part of
        // the working configuration), so only that one is released.
        // Verified by the user: FreeElementByConfigID(601500100, playerId) does
        // remove the buff; the argument order is (configId, entityId).
        std::int32_t cfg = 601500100;
        std::int32_t who = playerId;
        r.Invoke(release, nullptr, {&cfg, &who});
        if (g_core && g_core->log)
            g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                StringView("dumpling buff dropped on disable"));
        return Status(CABBIRD_STATUS_V1_OK);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}
CabbirdStatusV1 CABBIRD_CALL ReleaseAll(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& state = *static_cast<State*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Runtime r(*api, &state.cache);
        // Drop the per-target lock element too (601500101). ReleaseLock only
        // undoes the plugin old dictionary/element locks, so switching the plugin
        // OFF used to leave every guarded target still locked
        // (measured 03:4x: the boss stayed locked after the switch was turned off).
        auto* elementSystemCleanup =
            r.Class("Lens.Gameplay.Modules.BigWorld.AliveElementSystem");
        for (auto& [entity, held] : state.held) {
            try {
                auto id = entity;
                // Release the element FIRST, by id alone: DataOf/GetEntity can
                // fail while the entity is being torn down, and that used to skip
                // the release entirely (user 05:57: locks survived the switch-off).
                if (elementSystemCleanup != nullptr) {
                    auto* release = r.Method(elementSystemCleanup, "FreeElementByConfigID",
                        "System.Void", {"System.Int32", "System.Int32"}, true);
                    for (const auto config : {kTargetLockConfigId}) {
                        std::int32_t cfg = config;
                        std::int32_t who = id;
                        r.Invoke(release, nullptr, {&cfg, &who});
                    }
                }
                auto* handle = r.Invoke(r.Method(kManager, "GetEntity", kHandle, {kInt}, true), nullptr, {&id});
                auto* data = DataOf(r, handle);
                if (!data) continue;
                ReleaseTargetLock(r, data, id);
                ReleaseLock(r, data, held);
            } catch (...) {}
        }
        state.held.clear();
        g_locked.store(0, std::memory_order_relaxed);
        g_failed.store(false, std::memory_order_relaxed);
        if (g_core && g_core->log)
            g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                StringView("releaseAll done: locks removed from every guarded target"));
        return Success();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

const char* Toggle(bool value) { return value ? "true" : "false"; }
// The caller holds g_lock.
void PersistLocked() {
    const std::string document =
        std::string("{\"enabled\":") + Toggle(g_settings.enabled != 0) +
        ",\"interval\":" + std::to_string(g_settings.interval) +
        ",\"boss\":" + Toggle(g_settings.boss != 0) +
        ",\"rare\":" + Toggle(g_settings.rare != 0) +
        ",\"normal\":" + Toggle(g_settings.normal != 0) + "}";
    if (!g_save.Queue(document))
        Publish("settings.queue-failed", "Settings could not be queued for saving.");
}
void Persist() {
    std::scoped_lock guard(g_lock);
    PersistLocked();
}
std::uint32_t ClampInterval(std::uint32_t value) {
    return (std::max)(kMinimumInterval, (std::min)(value, kMaximumInterval));
}

void RestoreSettings() {
    std::size_t size{};
    std::uint32_t version{};
    auto status = g_config->read(g_config->user, StringView(kSettingsId), &version, {}, &size);
    if (status.code == CABBIRD_STATUS_V1_NOT_FOUND) return;
    if ((status.code != CABBIRD_STATUS_V1_OK && status.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) ||
        version != 1 || size == 0 || size > 4096)
        throw std::runtime_error(StatusDetail(status));
    std::vector<std::uint8_t> bytes(size);
    status = g_config->read(g_config->user, StringView(kSettingsId), &version,
        {bytes.data(), bytes.size()}, &size);
    if (status.code != CABBIRD_STATUS_V1_OK || version != 1 || size > bytes.size())
        throw std::runtime_error(StatusDetail(status));
    JsonNode document;
    status = g_json->parse(g_json->user, {reinterpret_cast<const char*>(bytes.data()), size}, &document.handle);
    if (status.code != CABBIRD_STATUS_V1_OK) throw std::runtime_error(StatusDetail(status));

    Settings restored;
    const auto boolean = [&](const char* key, int& target, bool required) {
        JsonNode node;
        const auto found = g_json->object_find(g_json->user, document.handle, StringView(key), &node.handle);
        if (found.code == CABBIRD_STATUS_V1_NOT_FOUND) {
            if (required) throw std::runtime_error("missing required setting");
            return;
        }
        std::int32_t value{};
        if (found.code != CABBIRD_STATUS_V1_OK ||
            g_json->boolean_value(g_json->user, node.handle, &value).code != CABBIRD_STATUS_V1_OK)
            throw std::runtime_error("boolean setting failed the registered contract");
        target = value != 0 ? 1 : 0;
    };
    boolean("enabled", restored.enabled, true);
    boolean("boss", restored.boss, false);
    boolean("rare", restored.rare, false);
    boolean("normal", restored.normal, false);
    JsonNode interval;
    const auto found = g_json->object_find(g_json->user, document.handle, StringView("interval"), &interval.handle);
    if (found.code == CABBIRD_STATUS_V1_OK) {
        double value{};
        if (g_json->number_value(g_json->user, interval.handle, &value).code != CABBIRD_STATUS_V1_OK ||
            !std::isfinite(value) || std::floor(value) != value ||
            value < kMinimumInterval || value > kMaximumInterval)
            throw std::runtime_error("interval failed the registered contract");
        restored.interval = static_cast<std::uint32_t>(value);
    } else if (found.code != CABBIRD_STATUS_V1_NOT_FOUND) {
        throw std::runtime_error("interval failed the registered contract");
    }
    std::scoped_lock guard(g_lock);
    g_settings = restored;
    g_effective = restored;
}

// ---------------------------------------------------------------------------
// Plugin entry points
// ---------------------------------------------------------------------------

CabbirdStatusV1 BindHotkeys(const CabbirdHostApiV1* host) {
    const auto toggle = [](const char* id, const char* key, const char* english, int Settings::* member) {
        return cabbird::plugins::FeatureHotkeys::Entry{id, key, english,
            [member] {
                std::scoped_lock guard(g_lock);
                return bool(g_effective.*member);
            },
            [member](bool value, bool transient) {
                std::scoped_lock guard(g_lock);
                g_effective.*member = value ? 1 : 0;
                if (transient || g_settings.*member == (value ? 1 : 0)) return;
                g_settings.*member = value ? 1 : 0;
                PersistLocked();
            },
            {}};
    };
    return g_hotkeys.Bind(host, g_text,
        {toggle("enable", "hotkeys.toggle", "Toggle the 1 HP lock", &Settings::enabled)});
}

// Runs on Game under a lifecycle lease before Stop/Unload. Only game state is
// restored here: the service contract forbids filesystem work in a cleanup.
CabbirdStatusV1 CABBIRD_CALL StopCleanup(void* raw) {
    auto& state = *static_cast<State*>(raw);
    try {
        bool ok = g_hotkeys.ReleaseHolds();
        if (!Succeeded(g_il2cpp->with_runtime_v2(g_il2cpp->user, ReleaseAll, &state))) ok = false;
        state.held.clear();
        g_locked.store(0, std::memory_order_relaxed);
        return ok ? Success() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** context) {
    if (!host || !context) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *context = nullptr;
    try {
        const Host services(host);
        g_core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        g_ui = services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        g_config = services.Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID).get();
        g_json = services.Query<CabbirdJsonServiceV1>(CABBIRD_JSON_SERVICE_V1_ID).get();
        g_notify = services.Query<CabbirdNotificationsServiceV1>(CABBIRD_NOTIFICATIONS_SERVICE_V1_ID).get();
        g_hook = services.Query<CabbirdHookServiceV1>(CABBIRD_HOOK_SERVICE_V1_ID).get();
        g_meta = services.Query<CabbirdUnityMetadataServiceV1>(CABBIRD_UNITY_METADATA_SERVICE_V1_ID).get();
        g_lifecycle = services.Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();
        const auto il2cpp = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        g_il2cpp = il2cpp && il2cpp->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? il2cpp.get() : nullptr;
        if (!g_core || g_core->struct_size < sizeof(*g_core) || !g_core->log ||
            !g_ui || g_ui->struct_size < sizeof(*g_ui) || !g_ui->begin_window || !g_ui->end_window ||
            !g_ui->checkbox || !g_ui->text || !g_ui->input_uint32 ||
            !g_config || g_config->struct_size < sizeof(*g_config) || !g_config->register_schema ||
            !g_config->read || !g_config->write_atomic ||
            !g_json || g_json->struct_size < sizeof(*g_json) || !g_json->parse || !g_json->release ||
            !g_json->object_find || !g_json->boolean_value || !g_json->number_value ||
            !g_lifecycle || g_lifecycle->struct_size < sizeof(*g_lifecycle) ||
            !g_lifecycle->register_stop_cleanup || !g_lifecycle->unregister_stop_cleanup ||
            !g_il2cpp || g_il2cpp->struct_size < sizeof(*g_il2cpp) || !g_il2cpp->with_runtime_v2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        g_text = cabbird::sdk::Localizer(host);
        g_save.Bind(host, g_config, kSettingsId, 1);
        g_state = {};
        {
            std::scoped_lock guard(g_lock);
            g_settings = {};
            g_effective = {};
        }
        g_locked.store(0);
        g_failed.store(false);
        g_applied = false;
        g_reported_enabled = false;
        g_next_pass = {};
        g_status.clear();
        CabbirdGenerationHandleV1 registration{};
        auto status = g_config->register_schema(g_config->user, StringView(kSettingsId), 1,
            Bytes(kSchema), &registration);
        if (status.code != CABBIRD_STATUS_V1_OK) return status;
        try { RestoreSettings(); }
        catch (const std::exception& error) {
            Publish("settings.restore-failed", "Saved settings could not be restored: {0}", error.what());
        }
        status = BindHotkeys(host);
        if (status.code != CABBIRD_STATUS_V1_OK) return status;
        status = g_lifecycle->register_stop_cleanup(g_lifecycle->user, StopCleanup, &g_state, &g_cleanup);
        if (!Succeeded(status)) return status;
        *context = &g_state;
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void*) {
    g_running.store(true);
    g_next_pass = {};
    return Success();
}

CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) {
    try {
        g_running.store(false);
        {
            std::scoped_lock guard(g_lock);
            g_settings.enabled = 0;
            g_effective = g_settings;
        }
        g_applied = false;
        // Game state was already restored by StopCleanup on Game; on_stop runs on the
        // lifecycle thread and cannot reach the runtime. Everything below is a check
        // that the cleanup really happened.
        bool ok = true;
        if (g_lifecycle != nullptr && g_cleanup.id) {
            const auto status = g_lifecycle->unregister_stop_cleanup(g_lifecycle->user, g_cleanup);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) g_cleanup = {};
            else ok = false;
        }
        if (!g_hotkeys.Stop()) ok = false;
        if (!g_save.Flush()) ok = false;
        if (!g_state.held.empty()) ok = false;
        return ok ? Success() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void CABBIRD_CALL Unload(void*) {
    try {
        g_save.Reset();
        g_core = nullptr; g_ui = nullptr; g_il2cpp = nullptr; g_config = nullptr; g_json = nullptr;
        g_notify = nullptr;
        g_text = {};
        g_status.clear();
        g_state = {};
    } catch (...) {}
}

void CABBIRD_CALL Update(void*, double) {
    try {
        if (!g_running.load()) return;
        {
            static std::uint32_t last_reported{}, last_em{};
            const auto total = g_dead_total.load();
            const auto em = g_emdead_calls.load();
            if (total != last_reported || em != last_em) {
                last_reported = total;
                last_em = em;
                if (g_core && g_core->log) {
                    const auto msg = "dead diag: calls=" + std::to_string(total) +
                        " guards=" + std::to_string(g_guard_count.load()) +
                        " lastSelf=" + std::to_string(g_last_dead_self.load()) +
                        " hit=" + std::to_string(g_last_dead_hit.load()) +
                        " mainCalls=" + std::to_string(g_main_calls.load()) +
                        " mainHit=" + std::to_string(g_main_hit.load()) +
                        " remote=" + std::to_string(g_remote_calls.load()) +
                        " check=" + std::to_string(g_check_calls.load()) +
                        " status=" + std::to_string(g_status_calls.load()) +
                        " statusHit=" + std::to_string(g_status_hit.load()) +
                        " emDead=" + std::to_string(g_emdead_calls.load()) +
                        " emDeadLast=" + std::to_string(g_emdead_last.load()) +
                        " remove=" + std::to_string(g_remove_calls.load()) +
                        " removeBlocked=" + std::to_string(g_remove_blocked.load()) +
                        " removeLast=" + std::to_string(g_remove_last.load()) +
                        " recv=" + std::to_string(g_recv_calls.load()) +
                        " recvLast=" + std::to_string(g_recv_last.load()) +
                        " onDead=" + std::to_string(g_ondead_calls.load()) +
                        " onDeadBlocked=" + std::to_string(g_ondead_blocked.load()) +
                        " onDying=" + std::to_string(g_ondying_calls.load()) +
                        " onDyingBlocked=" + std::to_string(g_ondying_blocked.load()) +
                        " phaseHp=" + std::to_string(g_phase_calls.load()) +
                        " phaseHpBlocked=" + std::to_string(g_phase_blocked.load()) +
                        " send=" + std::to_string(g_send_calls.load()) +
                        " sendLast=" + std::to_string(g_send_last.load()) +
                        " addHurt=" + std::to_string(g_addhurt_calls.load()) +
                        " addHurtTar=" + std::to_string(g_addhurt_tar.load()) +
                        " addHurtHp=" + std::to_string(g_addhurt_hp.load()) +
                        " addHurtCur=" + std::to_string(g_addhurt_cur.load()) +
                        " sendBi=" + std::to_string(g_sendbi_calls.load()) +
                        " srvHurt=" + std::to_string(g_srvhurt_calls.load()) +
                        " srvTar=" + std::to_string(g_srvhurt_tar.load()) +
                        " srvVal=" + std::to_string(g_srvhurt_val.load()) +
                        " srvHp=" + std::to_string(g_srvhurt_hp.load()) +
                        " srvMinHp=" + std::to_string(g_srvhurt_min_hp.load()) +
                        " addBuff=" + std::to_string(g_addbuff_calls.load()) +
                        " addBuffTar=" + std::to_string(g_addbuff_tar.load()) +
                        " addBuffOp=" + std::to_string(g_addbuff_op.load()) +
                        " addBuffUniq=" + std::to_string(g_addbuff_unique.load()) +
                        " injExec=" + std::to_string(g_injexec_calls.load()) +
                        " ourExec=" + std::to_string(g_our_injexec_hits.load()) +
                        " ourUid=" + std::to_string(g_our_element_uid.load()) +
                        " inject=" + std::to_string(g_inject_calls.load()) +
                        " injA=" + std::to_string(g_inject_a.load()) +
                        " injB=" + std::to_string(g_inject_b.load()) +
                        " injC=" + std::to_string(g_inject_c.load()) +
                        " injD=" + std::to_string(g_inject_d.load()) +
                        " injG=" + std::to_string(g_inject_g.load()) +
                        " | lockHp=" + std::to_string(g_lockhp_calls.load()) +
                        " lhA=" + std::to_string(g_lockhp_a.load()) +
                        " lhB=" + std::to_string(g_lockhp_b.load()) +
                        " lhC=" + std::to_string(g_lockhp_c.load()) +
                        " lhFlag=" + std::to_string(g_lockhp_flag.load()) +
                        " lockExec=" + std::to_string(g_lockexec_calls.load()) +
                        " parseU=" + std::to_string(g_parseu_calls.load()) +
                        " parseULocal=" + std::to_string(g_parseu_local.load()) +
                        " parseC=" + std::to_string(g_parsec_calls.load()) +
                        " setChild=" + std::to_string(g_setchild_calls.load()) +
                        " elemSync=" + std::to_string(g_elemsync_calls.load());
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(msg));
                }
            }
        }
        {
            static std::uint32_t last_dmg{}, last_guarded{}, last_flagged{},
                last_nonzero{}, last_cancelled{};
            const auto dmg = g_dmg_calls.load();
            const auto guarded = g_dmg_guarded.load();
            const auto flagged = g_dmg_flagged.load();
            const auto nonzero = g_dmg_nonzero.load();
            const auto cancelled = g_dmg_cancelled.load();
            if (dmg != last_dmg || guarded != last_guarded || flagged != last_flagged ||
                nonzero != last_nonzero || cancelled != last_cancelled) {
                last_dmg = dmg;
                last_guarded = guarded;
                last_flagged = flagged;
                last_nonzero = nonzero;
                last_cancelled = cancelled;
                if (g_core && g_core->log) {
                    const auto msg = "damage diag: records=" + std::to_string(dmg) +
                        " guardedHits=" + std::to_string(guarded) +
                        " flagged=" + std::to_string(flagged) +
                        " nonzero=" + std::to_string(nonzero) +
                        " cancelled=" + std::to_string(cancelled) +
                        " zeroed=" + std::to_string(g_dmg_zeroed.load()) +
                        " lastLockBlood=" + std::to_string(g_dmg_lock.load()) +
                        " lastExpectedHpChange=" + std::to_string(g_dmg_expect.load()) +
                        " lastRealDamage=" + std::to_string(g_dmg_real.load()) +
                        " expectedMin=" + std::to_string(g_dmg_min.load()) +
                        " expectedMax=" + std::to_string(g_dmg_max.load());
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(msg));
                }
            }
        }
        // Persist a fresh capture exactly once, outside the detour.
        {
            static bool loaded{};
            if (!loaded) {
                loaded = true;
                if (!g_captured.load(std::memory_order_acquire)) LoadCapture();
            }
            if (g_captured.load(std::memory_order_acquire) &&
                !g_capture_saved.load(std::memory_order_acquire)) {
                SaveCapture();
                g_capture_saved.store(true, std::memory_order_release);
                if (g_core && g_core->log) {
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView("capture: saved to disk"));
                }
            }
        }
        // Element injection probe. Printed on its own trigger so a dumpling use
        // shows up without needing a nearby death (the dead diag only fires when
        // the death counters move, which swallowed the 06:51 sample).
        {
            static std::uint32_t last_inject{}, last_addbuff{};
            const auto inject = g_inject_calls.load();
            const auto addbuff = g_addbuff_calls.load();
            if (inject != last_inject || addbuff != last_addbuff) {
                last_inject = inject;
                last_addbuff = addbuff;
                if (g_core && g_core->log) {
                    const auto msg = "inject diag: calls=" + std::to_string(inject) +
                        " A=" + std::to_string(g_inject_a.load()) +
                        " B=" + std::to_string(g_inject_b.load()) +
                        " C=" + std::to_string(g_inject_c.load()) +
                        " D=" + std::to_string(g_inject_d.load()) +
                        " G=" + std::to_string(g_inject_g.load()) +
                        " | addBuff=" + std::to_string(addbuff) +
                        " tar=" + std::to_string(g_addbuff_tar.load()) +
                        " op=" + std::to_string(g_addbuff_op.load()) +
                        " uniq=" + std::to_string(g_addbuff_unique.load()) +
                        " injExec=" + std::to_string(g_injexec_calls.load()) +
                        " ourExec=" + std::to_string(g_our_injexec_hits.load()) +
                        " ourUid=" + std::to_string(g_our_element_uid.load());
                    g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                        StringView(msg));
                }
            }
        }
        if (!g_hook_installed.load() && g_il2cpp && g_meta && g_hook)
            static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, InstallDeathHook, nullptr));
        // Desired first, then the hotkey helper may override the effective copy.
        {
            std::scoped_lock guard(g_lock);
            g_effective = g_settings;
        }
        g_hotkeys.Update();
        Settings effective;
        {
            std::scoped_lock guard(g_lock);
            effective = g_effective;
        }
        // Category switches changed -> drop the stale guard entries. Measured
        // 14:31: guards=12 stayed registered after 普通奇波 was switched off, so
        // the "has an enabled target" test kept passing and the buff was never
        // released.
        {
            if (effective.boss != g_last_boss_setting ||
                effective.rare != g_last_rare_setting ||
                effective.normal != g_last_normal_setting) {
                g_last_boss_setting = effective.boss;
                g_last_rare_setting = effective.rare;
                g_last_normal_setting = effective.normal;
                std::scoped_lock guard(g_guard_mutex);
                g_guard_networks.clear();
                g_guard_entities.clear();
                g_guard_count.store(0, std::memory_order_relaxed);
            }
        }
        // Report every switch change once, whichever input produced it.
        if (effective.enabled != (g_reported_enabled ? 1 : 0)) {
            g_reported_enabled = effective.enabled != 0;
            NotifyEnabled(g_reported_enabled);
        }
        if (!effective.enabled) {
            if (g_applied) {
                g_applied = false;
                g_next_pass = {};
                static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, ReleaseAll, &g_state));
                // Also drop the injected buff: ReleaseAll only clears the locks
                // this plugin created, not the element sitting on the player
                // (measured 14:32: switching the plugin off left the buff icon
                // up indefinitely).
                static_cast<void>(g_il2cpp->with_runtime_v2(
                    g_il2cpp->user, DropDumplingBuff, &g_state));
            }
            return;
        }
        g_applied = true;
        const auto now = Clock::now();
        if (now < g_next_pass) return;
        // A2/B variant: write the floor back as fast as possible so the corrected HP is
        // what reaches the server, instead of waiting a full 300 ms pass.
        // 20 ms instead of 50 ms (user request): shrinks the window in which the
        // bar is visibly below the floor. It does NOT stop the server-side death
        // (measured 12:01: death at 59 % client HP, batch triggerDead), so this
        // is a visual fix only -- see the doc section 46.
        // The pass cadence is exactly what the UI says ("刷新间隔", 10-5000 ms).
        // The old min(..., 20 ms) clamp was only there for the A2 write-back,
        // which is now disabled (kA2WriteBack=false); keeping it made the UI
        // interval meaningless and hid the real cost.
        g_next_pass = now + std::chrono::milliseconds(ClampInterval(effective.interval));
        PassRequest request{&g_state, effective};
        static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, LockPass, &request));
    } catch (...) {}
}

void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1* ui) {
    try {
        if (!ui || !g_running.load()) return;
        const auto title = g_text.Label("window.title", "Keep One HP", "keep-one-hp");
        int open = 1;
        const cabbird::sdk::UiWindow window(ui, title, &open);
        if (!window) {
            g_hotkeys.CancelCapture();
            return;
        }
        Settings edited;
        {
            std::scoped_lock guard(g_lock);
            edited = g_settings;
        }
        const auto previous = edited;
        const auto toggle = [&](const char* key, const char* fallback, int& value, const char* id) {
            int state = value != 0 ? 1 : 0;
            const auto text = g_text.Text(key, fallback) + "###" + id;
            if (ui->checkbox(ui->user, StringView(text), &state)) value = state != 0 ? 1 : 0;
        };
        toggle("settings.enabled", "Enabled", edited.enabled, "keep-one-hp-enabled");

        auto interval = edited.interval;
        const auto interval_label =
            g_text.Text("settings.interval", "Refresh interval (ms)") + "###keep-one-hp-interval";
        if (ui->input_uint32(ui->user, StringView(interval_label), &interval, 10, 100))
            edited.interval = ClampInterval(interval);
        const std::string interval_text = std::to_string(edited.interval);
        const std::string_view interval_values[]{interval_text};
        const auto interval_hint = g_text.Format("settings.interval-hint", "Range 10-5000 ms, current {0} ms",
            interval_values);
        ui->text(ui->user, StringView(interval_hint));

        toggle("settings.boss", "Keep bosses at about 5% HP", edited.boss, "keep-one-hp-boss");
        const auto boss_note = g_text.Text("settings.boss-note",
            "World bosses die by server decision; the client lock only covers normal/special Kibo");
        ui->text(ui->user, StringView(boss_note));
        toggle("settings.rare", "Keep rare / flash / color / starry Kibo at 1 HP", edited.rare,
            "keep-one-hp-rare");
        toggle("settings.normal", "Keep ordinary Kibo at 1 HP", edited.normal, "keep-one-hp-normal");

        const std::string locked_text = std::to_string(g_locked.load());
        const std::string_view locked_values[]{locked_text};
        const auto locked = g_text.Format("status.locked", "Locked monsters: {0}", locked_values);
        ui->text(ui->user, StringView(locked));
        if (g_failed.load()) {
            const auto failed = g_text.Text("status.failed-hint", "Lock pass failed, see the log");
            ui->text(ui->user, StringView(failed));
        }
        if (!(previous == edited)) {
            {
                std::scoped_lock guard(g_lock);
                g_settings = edited;
                g_effective = edited;
            }
            Persist();
        }
        g_hotkeys.Draw(ui);
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("laoyb114514.keep-one-hp"), StringView("Keep One HP"),
        StringView("laoyb114514 / yandifei"),
        StringView("1.0.0"), Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
