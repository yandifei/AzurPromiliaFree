#pragma once

#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/services/unity_metadata.h"
#include <map>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace combat {
using Object = CabbirdIl2CppObjectV1;
using Class = CabbirdIl2CppClassV1;
using Method = CabbirdMethodInfoV1;
using Root = CabbirdIl2CppGCHandleV1;
using View = cabbird::sdk::il2cpp::Context;
inline constexpr auto BigWorld = "Lens.Gameplay.Modules.BigWorld";
inline constexpr auto HandleType = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
inline constexpr auto EntityType = "Lens.Gameplay.Modules.BigWorld.Entity";
inline constexpr auto DataType = "Lens.Gameplay.Modules.BigWorld.BaseData";
inline constexpr auto ControlType = "Lens.Gameplay.Modules.BigWorld.ControlProperty";
inline constexpr auto AliveType = "Lens.Gameplay.Modules.BigWorld.AliveProperty";
inline constexpr auto AiType = "Lens.Gameplay.Modules.BigWorld.AIProperty";

inline void Require(bool condition, std::string message) {
    if (!condition) throw std::runtime_error(std::move(message));
}
struct Field { std::uint32_t offset{}, size{}; CabbirdFieldInfoV1* info{}; };
struct Cache {
    std::map<std::string, const Method*, std::less<>> methods;
    std::map<std::string, Field, std::less<>> fields;
};

// All access is within one borrowed Game runtime. Offsets come exclusively from
// the host's full-name/type/size validator; there is no second layout in this plugin.
class Runtime {
public:
    Runtime(const CabbirdIl2CppApiV2& api2, const CabbirdCoreServiceV1& core,
            const CabbirdUnityMetadataServiceV1& metadata, Cache& cache)
        : view(api2.v1), api(api2.v1), api2(api2), core(core), metadata(metadata), cache(cache) {
        Require(api2.struct_size >= sizeof(api2) && api2.api_version == 2 && api.struct_size >= sizeof(api) &&
            api.api_version == 1 && api2.il2cpp_class_is_valuetype && api2.il2cpp_method_get_class &&
            api.il2cpp_field_get_flags && api.il2cpp_field_static_get_value &&
            api.il2cpp_method_get_return_type && api.il2cpp_method_get_flags &&
            api2.il2cpp_field_set_value && api2.il2cpp_class_from_type && api2.il2cpp_class_value_size &&
            api2.il2cpp_field_get_offset,
            "IL2CPP v2 invocation functions are unavailable");
    }
    Class* FindClass(const char* namespaze, const char* name) const {
        auto* value = view.FindClassAnyImage(namespaze, name);
        Require(value != nullptr, std::string("Class unavailable: ") + namespaze + "." + name);
        return value;
    }
    Class* Type(Object* object) const {
        Require(object != nullptr, "Managed owner is unavailable");
        return api.il2cpp_object_get_class(object);
    }
    std::string TypeName(Class* klass) const { return view.TypeName(api.il2cpp_class_get_type(klass)); }
    const Method* Function(Class* klass, const char* name, std::initializer_list<const char*> parameters,
                           const char* result, bool isStatic = false) {
        std::string key = TypeName(klass) + ":" + name + (isStatic ? ":static:" : ":instance:") + result;
        for (auto* p : parameters) key += ":" + std::string(p);
        if (auto found = cache.methods.find(key); found != cache.methods.end()) return found->second;
        const Method* match{};
        for (auto* current = klass; current && !match; current = api.il2cpp_class_get_parent(current)) {
            void* iterator{};
            while (const auto* method = api.il2cpp_class_get_methods(current, &iterator)) {
                const char* candidate = api.il2cpp_method_get_name(method);
                if (!candidate || std::strcmp(candidate, name) || api.il2cpp_method_get_param_count(method) != parameters.size()) continue;
                std::uint32_t flags{};
                if (((api.il2cpp_method_get_flags(method, &flags) & 0x10U) != 0) != isStatic) continue;
                const auto returnType = view.TypeName(api.il2cpp_method_get_return_type(method));
                if (*result ? returnType != result : returnType == "System.Void") continue;
                bool same = true;
                std::size_t index{};
                for (auto* expected : parameters) {
                    if (view.TypeName(api.il2cpp_method_get_param(method, static_cast<std::uint32_t>(index++))) != expected) same = false;
                }
                if (!same) continue;
                Require(!match, std::string("Ambiguous method: ") + name);
                match = method;
            }
        }
        Require(match != nullptr, std::string("Method shape unavailable: ") + name);
        // runtime_invoke consumes the validated MethodInfo directly. Resolving a
        // native address by type name cannot re-find constructed generic or
        // nested owners (List<EntityHandle>, SkillProperty.Skill). Native hooks
        // have their own complete entry validation in the method-hook service.
        cache.methods.emplace(std::move(key), match);
        return match;
    }
    const Method* Function(Object* object, const char* name, std::initializer_list<const char*> args,
                           const char* result) { return Function(Type(object), name, args, result); }
    Object* Call(const Method* method, Object* object = nullptr, std::initializer_list<void*> args = {}) const {
        Object* result{};
        void* self = object;
        if (object && api2.il2cpp_class_is_valuetype(api2.il2cpp_method_get_class(method))) self = api.il2cpp_object_unbox(object);
        if (!view.Invoke(method, static_cast<Object*>(self), args.size() ? const_cast<void**>(args.begin()) : nullptr, &result))
            throw std::runtime_error("Managed invocation failed: " + TypeName(api2.il2cpp_method_get_class(method)) + "." +
                api.il2cpp_method_get_name(method));
        return result;
    }
    template<class T> T Value(const Method* method, Object* object = nullptr, std::initializer_list<void*> args = {}) const {
        auto* boxed = Call(method, object, args);
        Require(boxed != nullptr, "Managed value unavailable");
        T value{}; std::memcpy(&value, api.il2cpp_object_unbox(boxed), sizeof(value)); return value;
    }
    Field ResolveField(Object* object, const char* name, const char* type, std::uint32_t size) {
        const auto owner = TypeName(Type(object));
        auto key = owner + ":" + name + ":" + type + ":" + std::to_string(size);
        if (auto found = cache.fields.find(key); found != cache.fields.end()) return found->second;
        CabbirdUnityFieldRequestV1 request{sizeof(request), size,
            cabbird::sdk::StringView(owner), cabbird::sdk::StringView(name), cabbird::sdk::StringView(type)};
        CabbirdUnityFieldResultV1 resolved{sizeof(resolved)};
        Require(cabbird::sdk::Succeeded(metadata.resolve_instance_field(metadata.user, &request, &resolved)) && resolved.storage_size == size,
            std::string("Field validation failed: ") + owner + "." + name);
        auto* info = view.FindField(Type(object), name);
        Require(info && !(api.il2cpp_field_get_flags(info) & 0x10U) &&
            view.TypeName(api.il2cpp_field_get_type(info)) == type && api2.il2cpp_field_get_offset(info) == resolved.offset,
            "Managed field identity does not match validated metadata");
        Field result{resolved.offset, resolved.storage_size, info}; cache.fields.emplace(std::move(key), result); return result;
    }
    template<class T> T Read(Object* object, const char* name, const char* type) {
        const auto field = ResolveField(object, name, type, sizeof(T));
        T result{};
        api.il2cpp_field_get_value(object, field.info, &result);
        return result;
    }
    template<class T> void Write(Object* object, const char* name, const char* type, T value) {
        const auto field = ResolveField(object, name, type, sizeof(T));
        if constexpr (std::is_pointer_v<T>) api2.il2cpp_field_set_value(object, field.info, value);
        else api2.il2cpp_field_set_value(object, field.info, &value);
    }
    Object* Held(Root root) const { return root ? api.il2cpp_gchandle_get_target(root) : nullptr; }
    Root Keep(Object* object) const {
        auto root = object ? api.il2cpp_gchandle_new(object, false) : nullptr;
        Require(root != nullptr, "Managed owner could not be retained"); return root;
    }
    void Drop(Root& root) const { if (root) api.il2cpp_gchandle_free(root); root = nullptr; }
    Object* Data(Object* handle) {
        if (!handle) return nullptr;
        const bool valid = Value<bool>(Function(handle, "IsValid", {}, "System.Boolean"), handle);
        if (!valid) return nullptr;
        auto* entity = Call(Function(handle, "get_entity", {}, EntityType), handle);
        if (!entity) return nullptr;
        auto* field = view.FindField(Type(entity), "data");
        auto* declared = field ? api2.il2cpp_class_from_type(api.il2cpp_field_get_type(field)) : nullptr;
        auto* base = FindClass(BigWorld, "BaseData");
        Require(declared && !api2.il2cpp_class_is_valuetype(declared) &&
            api.il2cpp_class_is_assignable_from(base, declared), "Entity data reference shape is unavailable");
        const auto type = TypeName(declared);
        auto* data = Read<Object*>(entity, "data", type.c_str());
        Require(!data || api.il2cpp_class_is_assignable_from(base, Type(data)), "Entity data reference type mismatch");
        return data;
    }
    Object* Controlled() { return Data(Call(Function(FindClass(BigWorld, "EntityManager"), "get_ControllingEntity", {}, HandleType, true))); }
    Object* Player() {
        auto* cls = FindClass(BigWorld, "EntityManager");
        auto* field = view.FindField(cls, "<MainPlayer>k__BackingField");
        if (!field) field = view.FindField(cls, "MainPlayer");
        Require(field && (api.il2cpp_field_get_flags(field) & 0x10U) && view.TypeName(api.il2cpp_field_get_type(field)) == HandleType,
            "MainPlayer reference shape unavailable");
        Object* handle{}; api.il2cpp_field_static_get_value(field, &handle); return Data(handle);
    }
    const View view;
    const CabbirdIl2CppApiV1& api;
    const CabbirdIl2CppApiV2& api2;
private:
    const CabbirdCoreServiceV1& core;
    const CabbirdUnityMetadataServiceV1& metadata;
    Cache& cache;
};
} // namespace combat
