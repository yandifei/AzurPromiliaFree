// Hook probe: records every AliveProperty.AddLockHpData and LockHpElement.Execute
// call so the real dumpling chain can be read off the game itself instead of
// inferred. Detours only append to a lock-free ring; Update drains it to the log.
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/interop.h"
#include "cabbird/sdk/services/ui.h"
#include "cabbird/sdk/services/unity_metadata.h"

#include <atomic>
#include <cstdint>
#include <string>

namespace {
using namespace cabbird::sdk;

constexpr std::string_view kModule = "GameAssembly.dll";
constexpr std::string_view kAliveType = "Lens.Gameplay.Modules.BigWorld.AliveProperty";
constexpr std::string_view kLockType = "Lens.Gameplay.Modules.BigWorld.LockHpElement";

CabbirdStatusV1 Status(std::uint32_t c);
CabbirdStatusV1 Success();

struct Rec {
    std::uintptr_t self;
    std::int32_t a, b;
    std::int32_t c;
    std::uint32_t kind;  // 1 = AddLockHpData, 2 = LockHpElement.Execute
};
constexpr std::uint32_t kRing = 512;
Rec g_ring[kRing];
std::atomic<std::uint32_t> g_write{};
std::atomic<std::uint32_t> g_read{};

const CabbirdCoreServiceV1* g_core{};
const CabbirdHookServiceV1* g_hook{};
const CabbirdUnityMetadataServiceV1* g_meta{};
const CabbirdIl2CppServiceV2* g_il2cpp{};
std::uintptr_t g_add_orig{}, g_exec_orig{};
CabbirdGenerationHandleV1 g_add_handle{}, g_exec_handle{};
std::atomic_bool g_running{};
std::atomic_bool g_installed{};

// self -> entityId resolution. The detour only knows the AliveProperty pointer;
// walking the monster list and comparing data.aliveProperty addresses maps it to
// the entity the lock was actually applied to.
struct ResolveRequest {
    std::uintptr_t self{};
    std::string result;
};

CabbirdStatusV1 CABBIRD_CALL ResolveSelf(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& req = *static_cast<ResolveRequest*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        cabbird::plugins::native::Cache cache;
        cabbird::plugins::native::Runtime r(*api, &cache);
        auto* list = r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.EntityManager",
            "GetAllMonsters",
            "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>",
            {}, true));
        for (auto* h : r.Items(list)) {
            try {
                if (!h || !r.Value<bool>(r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(h),
                        "IsValid", "System.Boolean"), h))) continue;
                auto* e = r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(h), "get_entity",
                    "Lens.Gameplay.Modules.BigWorld.Entity"), h);
                if (!e) continue;
                auto* d = r.Ref(e, "data", "@ref");
                if (!d) continue;
                auto* pp = r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(d),
                    "get_aliveProperty", "Lens.Gameplay.Modules.BigWorld.AliveProperty"), d);
                if (!pp) continue;
                if (reinterpret_cast<std::uintptr_t>(pp) != req.self) continue;
                const auto id = r.Value<std::int32_t>(r.Invoke(r.Method(
                    r.Api().v1.il2cpp_object_get_class(d), "get_entityId", "System.Int32"), d));
                const auto hp = r.Value<float>(r.Invoke(r.Method(
                    r.Api().v1.il2cpp_object_get_class(pp), "get_hp", "System.Single"), pp));
                const auto maxHp = r.Value<float>(r.Invoke(r.Method(
                    r.Api().v1.il2cpp_object_get_class(pp), "get_maxHp", "System.Single"), pp));
                const auto lockTotal = r.Value<std::int32_t>(r.Invoke(r.Method(
                    r.Api().v1.il2cpp_object_get_class(pp), "get_lockTotalHpPercent", "System.Int32"), pp));
                const auto lockBar = r.Value<std::int32_t>(r.Invoke(r.Method(
                    r.Api().v1.il2cpp_object_get_class(pp), "get_lockHpPercent", "System.Int32"), pp));
                req.result = "self=" + std::to_string(req.self) + " -> entity=" + std::to_string(id) +
                    " hp=" + std::to_string(static_cast<int>(hp)) + "/" +
                    std::to_string(static_cast<int>(maxHp)) +
                    " lock=" + std::to_string(lockBar) + "/" + std::to_string(lockTotal);
                return Success();
            } catch (...) {}
        }
        req.result = "self=" + std::to_string(req.self) + " -> NOT in monster list (player/other)";
        return Success();
    } catch (...) {
        req.result = "self=" + std::to_string(req.self) + " -> resolve failed";
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 Status(std::uint32_t c) { return {c, 0, {}}; }
CabbirdStatusV1 Success() { return Status(CABBIRD_STATUS_V1_OK); }
void Log(const std::string& t) {
    if (g_core && g_core->log) g_core->log(g_core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(t));
}
void Push(Rec r) noexcept {
    const auto i = g_write.load(std::memory_order_relaxed);
    if (i - g_read.load(std::memory_order_acquire) >= kRing) return;
    g_ring[i % kRing] = r;
    g_write.store(i + 1, std::memory_order_release);
}

// Managed instance method: Int32 AddLockHpData(Int32 lower, Int32 upper, Boolean total).
// Native ABI is (self, lower, upper, total, MethodInfo*).
std::int32_t CABBIRD_CALL AddDetour(std::uintptr_t self, std::int32_t lower, std::int32_t upper,
    bool total, std::uintptr_t method) noexcept {
    Push({self, lower, upper, total ? 1 : 0, 1});
    if (!g_add_orig) return 0;
    return reinterpret_cast<std::int32_t(CABBIRD_CALL*)(std::uintptr_t, std::int32_t,
        std::int32_t, bool, std::uintptr_t)>(g_add_orig)(self, lower, upper, total, method);
}

// Managed instance method: Void Execute(). Native ABI is (self, MethodInfo*).
void CABBIRD_CALL ExecDetour(std::uintptr_t self, std::uintptr_t method) noexcept {
    Push({self, 0, 0, 0, 2});
    if (!g_exec_orig) return;
    reinterpret_cast<void(CABBIRD_CALL*)(std::uintptr_t, std::uintptr_t)>(g_exec_orig)(self, method);
}

bool Install(const CabbirdUnityMetadataServiceV1* meta, std::string_view type,
    std::string_view method, std::string_view ret,
    const CabbirdStringViewV1* params, std::size_t count, void* detour,
    std::uintptr_t& orig, CabbirdGenerationHandleV1& handle) {
    // resolve_method requires the complete shape; an empty parameter list is a
    // different (no-argument) method and resolving it fails with code 7.
    CabbirdUnityMethodRequestV1 req{sizeof(req), CABBIRD_UNITY_METHOD_V1_INSTANCE,
        StringView(kModule), StringView(type), StringView(method), StringView(ret), params, count};
    CabbirdUnityMethodResultV1 res{sizeof(res)};
    const auto st = meta->resolve_method(meta->user, &req, &res);
    if (!Succeeded(st) || !res.address) {
        Log("resolve failed for " + std::string(method) + " code=" + std::to_string(st.code));
        return false;
    }
    CabbirdHookRequestV1 hr{sizeof(hr), CABBIRD_HOOK_V1_FUNCTION, res.address, detour,
        StringView("hook-probe")};
    const auto created = g_hook->create(g_hook->user, &hr, &orig, &handle);
    Log("hook " + std::string(method) + " rva=0x" + std::to_string(res.rva) +
        " create=" + std::to_string(created.code) + " orig=" + std::to_string(orig));
    return Succeeded(created);
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** ctx) {
    if (!host || !ctx) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *ctx = nullptr;
    try {
        const Host sv(host);
        g_core = sv.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        g_hook = sv.Query<CabbirdHookServiceV1>(CABBIRD_HOOK_SERVICE_V1_ID).get();
        auto meta = sv.Query<CabbirdUnityMetadataServiceV1>(CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        g_meta = meta.get();
        const auto il = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        g_il2cpp = il && il->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? il.get() : nullptr;
        if (!g_core || !g_hook || !g_hook->create || !g_hook->release || !g_meta ||
            !g_meta->resolve_method || !g_il2cpp || !g_il2cpp->with_runtime_v2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        // Metadata resolution and hook creation are Game-domain only; doing this in
        // Load returns PERMISSION_DENIED (code 7).
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void*) { g_running.store(true); return Success(); }
CabbirdStatusV1 CABBIRD_CALL Stop(void*, std::uint32_t) {
    g_running.store(false);
    if (g_hook) {
        if (g_add_handle.id) static_cast<void>(g_hook->release(g_hook->user, g_add_handle));
        if (g_exec_handle.id) static_cast<void>(g_hook->release(g_hook->user, g_exec_handle));
    }
    g_add_handle = {};
    g_exec_handle = {};
    g_add_orig = 0;
    g_exec_orig = 0;
    return Success();
}
void CABBIRD_CALL Unload(void*) { g_core = nullptr; g_hook = nullptr; }

CabbirdStatusV1 CABBIRD_CALL InstallInGame(void*, const CabbirdIl2CppApiV2*) noexcept {
    try {
        if (!g_meta || !g_hook) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const CabbirdStringViewV1 addParams[] = {
            StringView("System.Int32"), StringView("System.Int32"), StringView("System.Boolean")};
        Install(g_meta, kAliveType, "AddLockHpData", "System.Int32", addParams, 3,
            reinterpret_cast<void*>(&AddDetour), g_add_orig, g_add_handle);
        Install(g_meta, kLockType, "Execute", "System.Void", nullptr, 0,
            reinterpret_cast<void*>(&ExecDetour), g_exec_orig, g_exec_handle);
        g_installed.store(true);
        return Success();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void CABBIRD_CALL Update(void*, double) {
    if (!g_running.load()) return;
    if (!g_installed.load()) {
        static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, InstallInGame, nullptr));
    }
    auto r = g_read.load(std::memory_order_acquire);
    const auto w = g_write.load(std::memory_order_acquire);
    std::string out;
    std::vector<std::uintptr_t> selfs;
    for (; r != w; ++r) {
        const auto& rec = g_ring[r % kRing];
        if (rec.kind == 1)
            out += "AddLock self=" + std::to_string(rec.self) + " lower=" + std::to_string(rec.a) +
                " upper=" + std::to_string(rec.b) + " total=" + std::to_string(rec.c) + "\n";
        else
            out += "Execute self=" + std::to_string(rec.self) + "\n";
        if (std::find(selfs.begin(), selfs.end(), rec.self) == selfs.end()) selfs.push_back(rec.self);
    }
    g_read.store(w, std::memory_order_release);
    if (!out.empty()) Log("[HOOK-PROBE]\n" + out);
    // Map each distinct pointer to the entity it belongs to, so a lock can be
    // attributed instead of guessed from the pointer value.
    for (const auto self : selfs) {
        ResolveRequest req{};
        req.self = self;
        static_cast<void>(g_il2cpp->with_runtime_v2(g_il2cpp->user, ResolveSelf, &req));
        if (!req.result.empty()) Log("[HOOK-PROBE] " + req.result);
    }
}

void CABBIRD_CALL Draw(void*, const CabbirdUiServiceV1* ui) {
    try {
        if (!ui || !g_running.load()) return;
        int open = 1;
        if (!ui->begin_window(ui->user, StringView("Hook Probe###hook-probe"), &open, 0)) {
            ui->end_window(ui->user); return;
        }
        const std::string s = "hooks: add=" + std::to_string(g_add_handle.id) +
            " exec=" + std::to_string(g_exec_handle.id) +
            " records=" + std::to_string(g_write.load());
        ui->text(ui->user, StringView(s));
        ui->end_window(ui->user);
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d)) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("yandifei.hook-probe"), StringView("Hook Probe"), StringView("yandifei"),
        StringView("0.0.1"), Load, Start, Stop, Unload, Update, Draw};
    return Success();
}
