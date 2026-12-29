// Scoped native hooks, installed only after complete runtime method/field validation.
// This file is included after Context inside plugin.cpp's anonymous namespace.
std::atomic<Context*> activeContext{};
struct Callback {
    Context& c;
    CabbirdGenerationHandleV1 lease{};
    explicit Callback(Context& c, const MethodHook& hook) : c(c) {
        if (!Succeeded(c.hooks->begin_callback(c.hooks->user, hook.info.handle, &lease))) lease = {};
    }
    ~Callback() { if (lease.id) static_cast<void>(c.hooks->end_callback(c.hooks->user, lease)); }
    explicit operator bool() const { return lease.id != 0; }
};
bool Matches(const MethodHook& hook, const Method* method) noexcept {
    return !(hook.info.flags & CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED) || hook.method == method;
}
bool ControlledStillCurrent(Context& c) noexcept {
    CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
    return Succeeded(c.player->snapshot(c.player->user, &snapshot)) && PlayerValid(snapshot) &&
        snapshot.entity_id == c.controlledData.load(std::memory_order_acquire);
}
template<class T> bool NativeRead(Context& c, std::uintptr_t object, std::uint32_t offset, T& value) noexcept {
    return object && Succeeded(c.core->read_memory(c.core->user, object + offset,
        {reinterpret_cast<std::uint8_t*>(&value), sizeof(value)}));
}
std::uintptr_t NativeData(Context& c, Object* object, const DataRoute& route) noexcept {
    auto value = reinterpret_cast<std::uintptr_t>(object);
    if (route.kind == 1) return value;
    if (route.kind == 3 && !NativeRead(c, value, route.entityOffset, value)) return 0;
    if (route.kind >= 2 && !NativeRead(c, value, route.dataOffset, value)) return 0;
    return route.kind ? value : 0;
}
void __fastcall DodgeDetour(Object* handle, std::int32_t state, const Method* method) noexcept {
    auto* c = activeContext.load(std::memory_order_acquire);
    if (!c) return;
    const auto& hook = c->methodHooks[0];
    using Fn = void(__fastcall*)(Object*, std::int32_t, const Method*);
    const auto original = reinterpret_cast<Fn>(hook.info.original);
    Callback callback(*c, hook);
    if (callback && Matches(hook, method) && c->sprintEnabled.load() && GetCurrentThreadId() == c->gameThread.load() && ControlledStillCurrent(*c) &&
        NativeData(*c, handle, c->handleRoute) == c->controlledData.load()) return;
    try { original(handle, state, method); } catch (...) {}
}
void Stamina(Context& c, std::size_t index, Object* self, float value, const Method* method) {
    const auto& hook = c.methodHooks[index];
    using Fn = void(__fastcall*)(Object*, float, const Method*);
    const auto original = reinterpret_cast<Fn>(hook.info.original);
    Callback callback(c, hook);
    if (callback && Matches(hook, method) && c.sprintEnabled.load() && GetCurrentThreadId() == c.gameThread.load() && ControlledStillCurrent(c) &&
        reinterpret_cast<std::uintptr_t>(self) == c.controlledData.load()) {
        float current{}, maximum = c.maximumStamina.load();
        const auto raw = reinterpret_cast<std::uintptr_t>(self);
        if (index == 1) {
            std::uintptr_t property{};
            if (NativeRead(c, raw, c.mountPropertyOffset, property)) NativeRead(c, property, c.maximumStaminaOffset, maximum);
            NativeRead(c, raw, c.currentMountStaminaOffset, current);
        } else NativeRead(c, raw, c.currentPetStaminaOffset, current);
        if (std::isfinite(value) && value > maximum && value < 100000) c.maximumStamina.store(maximum = value);
        if (std::isfinite(current) && current > maximum && current < 100000) c.maximumStamina.store(maximum = current);
        if (std::isfinite(maximum)) value = std::max(value, maximum);
    }
    original(self, value, method);
}
void __fastcall MountStaminaDetour(Object* self, float value, const Method* method) noexcept {
    if (auto* c = activeContext.load(std::memory_order_acquire)) try { Stamina(*c, 1, self, value, method); } catch (...) {}
}
void __fastcall PetStaminaDetour(Object* self, float value, const Method* method) noexcept {
    if (auto* c = activeContext.load(std::memory_order_acquire)) try { Stamina(*c, 2, self, value, method); } catch (...) {}
}

std::uint32_t FieldOffset(Context& c, const char* owner, const char* name, const char* type, std::uint32_t size) {
    CabbirdUnityFieldRequestV1 request{sizeof(request), size, StringView(owner), StringView(name), StringView(type)};
    CabbirdUnityFieldResultV1 result{sizeof(result)};
    Require(Succeeded(c.metadata->resolve_instance_field(c.metadata->user, &request, &result)) && result.storage_size == size,
        std::string("Native field shape unavailable: ") + owner + "." + name);
    return result.offset;
}
DataRoute Route(Context& c, Runtime& r, Class* type) {
    const auto derives = [&](const char* name){ return r.api.il2cpp_class_is_assignable_from(r.FindClass(BigWorld, name), type); };
    if (derives("BaseData")) return {1, 0, 0};
    DataRoute route;
    if (derives("Entity")) route.kind = 2;
    else if (derives("EntityHandle")) {
        route.kind = 3;
        route.entityOffset = FieldOffset(c, HandleType, "<entity>k__BackingField", EntityType, sizeof(void*));
    } else throw std::runtime_error("Damage argument is not an entity, handle or data object");
    route.dataOffset = FieldOffset(c, EntityType, "data", DataType, sizeof(void*));
    return route;
}
void Install(Context& c, Runtime& r, std::size_t index, Class* cls, const char* name,
             const std::vector<std::string>& parameters, const std::string& result, bool isStatic, void* detour, const Method* method) {
    auto& hook = c.methodHooks[index];
    if (hook.info.handle.id) {
        Require(Succeeded(c.hooks->refresh(c.hooks->user, hook.info.handle)), "Method hook dispatch ownership changed"); return;
    }
    std::vector<CabbirdStringViewV1> args;
    for (const auto& value : parameters) args.push_back(StringView(value));
    const auto owner = r.TypeName(cls);
    CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
    request.method = {sizeof(request.method), static_cast<std::uint32_t>(isStatic ? CABBIRD_UNITY_METHOD_V1_STATIC : CABBIRD_UNITY_METHOD_V1_INSTANCE),
        StringView("GameAssembly.dll"), StringView(owner), StringView(name), StringView(result), args.data(), args.size()};
    request.detour = detour;
    request.passthrough = &hook.info.original;
    const std::string label = "combat-tools-" + std::to_string(index);
    request.label = StringView(label);
    hook.method = method;
    Require(Succeeded(c.hooks->create(c.hooks->user, &request, &hook.info)), std::string("Method hook unavailable: ") + name);
}
void EnsureSprintHooks(Context& c, Runtime& r) {
    try {
        c.handleRoute = Route(c, r, r.FindClass(BigWorld, "EntityHandle"));
        c.mountPropertyOffset = FieldOffset(c, "Lens.Gameplay.Modules.BigWorld.MountData", "<mountProperty>k__BackingField", "Lens.Gameplay.Modules.BigWorld.BaseMountProperty", sizeof(void*));
        c.maximumStaminaOffset = FieldOffset(c, "Lens.Gameplay.Modules.BigWorld.BaseMountProperty", "<paragliderMaxStamina>k__BackingField", "System.Single", 4);
        c.currentMountStaminaOffset = FieldOffset(c, "Lens.Gameplay.Modules.BigWorld.MountData", "<paragliderStamina>k__BackingField", "System.Single", 4);
        c.currentPetStaminaOffset = FieldOffset(c, "Lens.Gameplay.Modules.BigWorld.PetData", "<paragliderStamina>k__BackingField", "System.Single", 4);
        auto* utility = r.FindClass(BigWorld, "MountControlUtility");
        const auto* dodge = r.Function(utility, "SetDodgeCoolDown", {HandleType, "Lens.Gameplay.Modules.BigWorld.EFsmStateType"}, "System.Void", true);
        Install(c, r, 0, utility, "SetDodgeCoolDown", {HandleType, "Lens.Gameplay.Modules.BigWorld.EFsmStateType"}, "System.Void", true, reinterpret_cast<void*>(DodgeDetour), dodge);
        for (std::size_t i = 1; i <= 2; ++i) {
            auto* cls = r.FindClass(BigWorld, i == 1 ? "MountData" : "PetData");
            const auto* method = r.Function(cls, "SetParagliderStamina", {"System.Single"}, "System.Void");
            Install(c, r, i, cls, "SetParagliderStamina", {"System.Single"}, "System.Void", false,
                i == 1 ? reinterpret_cast<void*>(MountStaminaDetour) : reinterpret_cast<void*>(PetStaminaDetour), method);
        }
    } catch (...) { c.sprintEnabled.store(false); throw; }
}
