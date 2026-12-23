#pragma once

#include "cabbird/sdk/il2cpp.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// Built-in plugin helpers. Runtime and every returned managed object are scoped
// to one Game with_runtime_v2 callback. Cache contains runtime-owned metadata
// only. Cross-frame owners retain SDK GC handles, never this borrowed API view.
namespace cabbird::plugins::native {
using Object = CabbirdIl2CppObjectV1;
using ClassInfo = CabbirdIl2CppClassV1;
using MethodInfo = CabbirdMethodInfoV1;
using FieldInfo = CabbirdFieldInfoV1;
using TypeInfo = CabbirdIl2CppTypeV1;

inline void Require(bool value, std::string_view reason) {
    if (!value) throw std::runtime_error(std::string(reason));
}
inline std::string Canonical(std::string_view name) {
    std::string result(name);
    for (auto& c : result) if (c == '+' || c == '/') c = '.';
    return result;
}
template<class T> constexpr std::string_view ScalarName() {
    if constexpr (std::is_same_v<T, bool>) return "System.Boolean";
    else if constexpr (std::is_same_v<T, std::int8_t>) return "System.SByte";
    else if constexpr (std::is_same_v<T, std::uint8_t>) return "System.Byte";
    else if constexpr (std::is_same_v<T, std::int16_t>) return "System.Int16";
    else if constexpr (std::is_same_v<T, std::uint16_t>) return "System.UInt16";
    else if constexpr (std::is_same_v<T, std::int32_t>) return "System.Int32";
    else if constexpr (std::is_same_v<T, std::uint32_t>) return "System.UInt32";
    else if constexpr (std::is_same_v<T, std::int64_t>) return "System.Int64";
    else if constexpr (std::is_same_v<T, std::uint64_t>) return "System.UInt64";
    else if constexpr (std::is_same_v<T, float>) return "System.Single";
    else if constexpr (std::is_same_v<T, double>) return "System.Double";
    else return {};
}
struct FieldShape {
    ClassInfo* owner{};
    std::string name;
    std::size_t size{};
    bool reference{}, is_static{};
};
struct Cache {
    std::map<std::string, ClassInfo*, std::less<>> classes;
    std::map<std::tuple<ClassInfo*, std::string, std::string, std::vector<std::string>, bool>, const MethodInfo*> methods;
    std::map<std::tuple<ClassInfo*, std::string, std::string, bool>, FieldInfo*> fields;
    std::map<FieldInfo*, FieldShape> field_shapes;
};

class Runtime {
public:
    explicit Runtime(const CabbirdIl2CppApiV2& api, Cache* cache = nullptr)
        : api_(api), cache_(cache ? *cache : local_cache_) {
        Require(api.struct_size >= sizeof(api) && api.api_version == 2 &&
            api.v1.struct_size >= sizeof(api.v1) && api.v1.api_version == 1,
            "Native runtime requires IL2CPP API V2");
        const auto& v = api.v1;
        Require(v.il2cpp_domain_get && v.il2cpp_domain_get_assemblies && v.il2cpp_assembly_get_image &&
            v.il2cpp_class_from_name && v.il2cpp_class_get_parent && v.il2cpp_class_get_type &&
            v.il2cpp_class_get_field_from_name && v.il2cpp_class_is_assignable_from &&
            v.il2cpp_field_get_type && v.il2cpp_field_get_value && v.il2cpp_field_static_get_value &&
            v.il2cpp_field_get_flags && v.il2cpp_class_get_methods && v.il2cpp_method_get_name &&
            v.il2cpp_method_get_param && v.il2cpp_method_get_param_count && v.il2cpp_method_get_return_type &&
            v.il2cpp_method_get_flags && v.il2cpp_type_get_name && v.il2cpp_type_get_object &&
            v.il2cpp_object_get_class && v.il2cpp_runtime_invoke && v.il2cpp_object_unbox &&
            v.il2cpp_gchandle_new && v.il2cpp_gchandle_get_target && v.il2cpp_gchandle_free && v.il2cpp_free &&
            api.il2cpp_object_new && api.il2cpp_field_set_value && api.il2cpp_array_new &&
            api.il2cpp_class_is_valuetype && api.il2cpp_class_is_enum && api.il2cpp_class_value_size &&
            api.il2cpp_class_instance_size && api.il2cpp_class_from_type && api.il2cpp_field_get_offset &&
            api.il2cpp_method_get_class && api.il2cpp_type_is_byref && api.il2cpp_object_get_virtual_method,
            "Native runtime metadata or object API is incomplete");
    }
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;
    ~Runtime() { for (auto handle : owned_) api_.v1.il2cpp_gchandle_free(handle); }
    [[nodiscard]] const CabbirdIl2CppApiV2& Api() const noexcept { return api_; }
    [[nodiscard]] sdk::il2cpp::Context View() const { return sdk::il2cpp::Context(api_.v1); }
    [[nodiscard]] std::string TypeName(const TypeInfo* type) const { return View().TypeName(type); }
    [[nodiscard]] std::string TypeName(Object* object) const {
        return object ? TypeName(api_.v1.il2cpp_class_get_type(api_.v1.il2cpp_object_get_class(object))) : std::string{};
    }
    [[nodiscard]] bool Is(Object* object, ClassInfo* type) const {
        return object && type && api_.v1.il2cpp_class_is_assignable_from(type, api_.v1.il2cpp_object_get_class(object));
    }
    Object* Keep(Object* object) {
        if (!object) return nullptr;
        const auto handle = api_.v1.il2cpp_gchandle_new(object, false);
        Require(handle != nullptr, "Native object GC handle unavailable");
        try { owned_.push_back(handle); } catch (...) { api_.v1.il2cpp_gchandle_free(handle); throw; }
        return object;
    }
    ClassInfo* Class(std::string_view full) {
        const auto key = Canonical(full);
        if (auto found = cache_.classes.find(key); found != cache_.classes.end()) return found->second;
        std::size_t count{};
        auto* domain = api_.v1.il2cpp_domain_get();
        Require(domain != nullptr, "IL2CPP domain unavailable");
        const auto** assemblies = api_.v1.il2cpp_domain_get_assemblies(domain, &count);
        Require(assemblies && count <= 4096, "IL2CPP assembly list unavailable");
        const auto dot = full.rfind('.');
        const std::string ns(dot == full.npos ? "" : full.substr(0, dot));
        const std::string name(full.substr(dot == full.npos ? 0 : dot + 1));
        ClassInfo* selected{};
        for (std::size_t i{}; i < count; ++i) {
            const auto* image = api_.v1.il2cpp_assembly_get_image(assemblies[i]);
            if (!image) continue;
            auto* candidate = api_.v1.il2cpp_class_from_name(image, ns.c_str(), name.c_str());
            if (!candidate) continue;
            if (Canonical(TypeName(api_.v1.il2cpp_class_get_type(candidate))) != key) continue;
            Require(!selected || selected == candidate, "Managed type is ambiguous: " + key);
            selected = candidate;
        }
        // Nested display classes are not class_from_name entries on all builds.
        if (!selected && api_.il2cpp_image_get_class_count && api_.il2cpp_image_get_class) {
            for (std::size_t i{}; i < count; ++i) {
                const auto* image = api_.v1.il2cpp_assembly_get_image(assemblies[i]);
                if (!image) continue;
                const auto classes = api_.il2cpp_image_get_class_count(image);
                Require(classes <= 1000000, "Managed image class count is invalid");
                for (std::size_t j{}; j < classes; ++j) {
                    auto* candidate = api_.il2cpp_image_get_class(image, j);
                    if (!candidate || Canonical(TypeName(api_.v1.il2cpp_class_get_type(candidate))) != key) continue;
                    Require(!selected || selected == candidate, "Managed type is ambiguous: " + key);
                    selected = candidate;
                }
            }
        }
        Require(selected != nullptr, "Managed type unavailable: " + key);
        cache_.classes.emplace(key, selected);
        return selected;
    }
    bool Matches(const TypeInfo* type, std::string_view expected) const {
        if (!type) return false;
        if (expected == "@ref" || expected == "@value" || expected == "@enum32") {
            if (api_.il2cpp_type_is_byref(type)) return false;
            auto* cls = api_.il2cpp_class_from_type(type);
            if (!cls) return false;
            if (expected == "@ref") return !api_.il2cpp_class_is_valuetype(cls);
            if (expected == "@value") return api_.il2cpp_class_is_valuetype(cls);
            if (!api_.il2cpp_class_is_enum(cls)) return false;
            auto* underlying = api_.v1.il2cpp_class_get_field_from_name(cls, "value__");
            return underlying && TypeName(api_.v1.il2cpp_field_get_type(underlying)) == "System.Int32";
        }
        return Canonical(TypeName(type)) == Canonical(expected) &&
            api_.il2cpp_type_is_byref(type) == expected.ends_with('&');
    }
    const MethodInfo* TryMethod(ClassInfo* cls, std::string_view name, std::string_view result,
                                std::initializer_list<std::string_view> parameters = {}, bool is_static = false) {
        std::vector<std::string> args; for (auto type : parameters) args.emplace_back(type);
        const auto key = std::make_tuple(cls, std::string(name), std::string(result), args, is_static);
        if (auto found = cache_.methods.find(key); found != cache_.methods.end()) return found->second;
        const MethodInfo* selected{};
        for (auto* owner = cls; owner && !selected;
             owner = name == ".ctor" || name == ".cctor" ? nullptr : api_.v1.il2cpp_class_get_parent(owner)) {
            void* iterator{};
            while (const auto* method = api_.v1.il2cpp_class_get_methods(owner, &iterator)) {
                const char* actual = api_.v1.il2cpp_method_get_name(method);
                if (!actual || actual != name || api_.v1.il2cpp_method_get_param_count(method) != args.size() ||
                    !Matches(api_.v1.il2cpp_method_get_return_type(method), result)) continue;
                std::uint32_t implementation{};
                if (bool(api_.v1.il2cpp_method_get_flags(method, &implementation) & 0x10U) != is_static) continue;
                bool match = true;
                for (std::uint32_t i{}; i < args.size(); ++i)
                    if (!Matches(api_.v1.il2cpp_method_get_param(method, i), args[i])) { match = false; break; }
                if (!match) continue;
                Require(!selected, "Managed method is ambiguous: " + std::string(name));
                selected = method;
            }
        }
        if (selected) cache_.methods.emplace(key, selected);
        return selected;
    }
    const MethodInfo* Method(ClassInfo* cls, std::string_view name, std::string_view result,
                            std::initializer_list<std::string_view> parameters = {}, bool is_static = false) {
        const auto* method = TryMethod(cls, name, result, parameters, is_static);
        Require(method != nullptr, "Managed method shape unavailable: " + std::string(name));
        return method;
    }
    const MethodInfo* Method(std::string_view type, std::string_view name, std::string_view result,
                            std::initializer_list<std::string_view> parameters = {}, bool is_static = false) {
        return Method(Class(type), name, result, parameters, is_static);
    }
    const MethodInfo* TryMethod(std::string_view type, std::string_view name, std::string_view result,
                               std::initializer_list<std::string_view> parameters = {}, bool is_static = false) {
        return TryMethod(Class(type), name, result, parameters, is_static);
    }
    FieldInfo* TryField(ClassInfo* cls, std::string_view name, std::string_view type, bool is_static = false) {
        const auto key = std::make_tuple(cls, std::string(name), std::string(type), is_static);
        if (auto found = cache_.fields.find(key); found != cache_.fields.end()) return found->second;
        const std::string owned(name);
        for (auto* owner = cls; owner; owner = api_.v1.il2cpp_class_get_parent(owner)) {
            auto* field = api_.v1.il2cpp_class_get_field_from_name(owner, owned.c_str());
            if (!field) continue;
            if (bool(api_.v1.il2cpp_field_get_flags(field) & 0x10U) != is_static ||
                !Matches(api_.v1.il2cpp_field_get_type(field), type)) return nullptr;
            // Some IL2CPP exports search base classes themselves. Recover the
            // actual declaring class so Reflection uses the same field.
            auto* declaring = owner;
            while (auto* parent = api_.v1.il2cpp_class_get_parent(declaring)) {
                if (api_.v1.il2cpp_class_get_field_from_name(parent, owned.c_str()) != field) break;
                declaring = parent;
            }
            auto* value_class = api_.il2cpp_class_from_type(api_.v1.il2cpp_field_get_type(field));
            Require(value_class && !api_.il2cpp_type_is_byref(api_.v1.il2cpp_field_get_type(field)), "Invalid managed field type");
            const bool reference = !api_.il2cpp_class_is_valuetype(value_class);
            std::uint32_t alignment{};
            const auto value_size = reference ? sizeof(void*) : static_cast<std::size_t>(api_.il2cpp_class_value_size(value_class, &alignment));
            Require(value_size > 0 && value_size <= 1024 * 1024, "Invalid managed field storage size");
            if (!is_static) {
                const auto size = api_.il2cpp_class_instance_size(declaring);
                const auto offset = api_.il2cpp_field_get_offset(field);
                Require(size > 0 && offset <= static_cast<std::size_t>(size) && value_size <= static_cast<std::size_t>(size) - offset,
                    "Managed field exceeds its instance storage");
            }
            cache_.field_shapes[field] = {declaring, owned, value_size, reference, is_static};
            cache_.fields.emplace(key, field);
            return field;
        }
        return nullptr;
    }
    FieldInfo* Field(ClassInfo* cls, std::string_view name, std::string_view type, bool is_static = false) {
        auto* field = TryField(cls, name, type, is_static);
        Require(field != nullptr, "Managed field shape unavailable: " + std::string(name));
        return field;
    }
    FieldInfo* Field(std::string_view owner, std::string_view name, std::string_view type, bool is_static = false) {
        return Field(Class(owner), name, type, is_static);
    }
    FieldInfo* TryField(std::string_view owner, std::string_view name, std::string_view type, bool is_static = false) {
        return TryField(Class(owner), name, type, is_static);
    }
    void* Payload(Object* boxed, std::size_t expected_size = 0) const {
        Require(boxed != nullptr, "Managed value is null");
        auto* cls = api_.v1.il2cpp_object_get_class(boxed);
        Require(cls && api_.il2cpp_class_is_valuetype(cls), "Managed object is not a boxed value");
        std::uint32_t alignment{};
        const auto size = api_.il2cpp_class_value_size(cls, &alignment);
        auto* payload = api_.v1.il2cpp_object_unbox(boxed);
        Require(size > 0 && alignment && payload && (reinterpret_cast<std::uintptr_t>(payload) % alignment) == 0 &&
            (!expected_size || static_cast<std::size_t>(size) == expected_size), "Managed value storage mismatch");
        return payload;
    }
    template<class T> T Value(Object* boxed, std::string_view expected = ScalarName<T>()) const {
        static_assert(std::is_trivially_copyable_v<T>);
        Require(!expected.empty() && boxed && ScalarCompatible<T>(api_.v1.il2cpp_class_get_type(api_.v1.il2cpp_object_get_class(boxed)), expected),
            "Managed scalar type mismatch");
        T result{}; std::memcpy(&result, Payload(boxed, sizeof(T)), sizeof(T)); return result;
    }
    Object* Invoke(const MethodInfo* method, Object* object, std::span<void* const> arguments) {
        Require(method && api_.v1.il2cpp_method_get_param_count(method) == arguments.size(), "Managed invocation argument count mismatch");
        std::uint32_t implementation{};
        const auto flags = api_.v1.il2cpp_method_get_flags(method, &implementation);
        const auto method_name = [&] {
            return TypeName(api_.v1.il2cpp_class_get_type(api_.il2cpp_method_get_class(method))) + "." +
                api_.v1.il2cpp_method_get_name(method);
        };
        void* receiver = object;
        if (!(flags & 0x10U)) {
            if (!object) throw std::runtime_error("Managed instance receiver is null: " + method_name());
            auto* declaring = api_.il2cpp_method_get_class(method);
            if (!declaring || !Is(object, declaring))
                throw std::runtime_error("Managed invocation receiver type mismatch: " + method_name() + " received " + TypeName(object));
            if ((flags & 0x40U) != 0) {
                method = api_.il2cpp_object_get_virtual_method(object, method);
                Require(method != nullptr, "Managed virtual implementation unavailable");
                declaring = api_.il2cpp_method_get_class(method);
            }
            if (api_.il2cpp_class_is_valuetype(declaring)) receiver = Payload(object);
        }
        Object *result{}, *exception{};
        const bool succeeded = View().Invoke(method, static_cast<Object*>(receiver),
            arguments.size() ? const_cast<void**>(arguments.data()) : nullptr, &result, &exception);
        if (!succeeded) {
            auto detail = "Managed invocation failed: " + method_name();
            if (exception) {
                Keep(exception);
                detail += " raised " + TypeName(exception);
                // Read Exception's message through checked metadata. Calling
                // ToString/get_Message here could invoke failing game code again.
                try {
                    if (auto* field = TryField(api_.v1.il2cpp_object_get_class(exception), "_message", "System.String")) {
                        if (auto message = View().ReadString(Read<Object*>(exception, field)); message && !message->empty())
                            detail += ": " + *message;
                    }
                } catch (...) {} // Preserve the original failure if diagnostics are unavailable.
            }
            throw std::runtime_error(detail);
        }
        return Keep(result);
    }
    Object* Invoke(const MethodInfo* method, Object* object = nullptr, std::initializer_list<void*> arguments = {}) {
        return Invoke(method, object, std::span<void* const>(arguments.begin(), arguments.size()));
    }
    template<class T> T Read(Object* object, FieldInfo* field) {
        const auto& shape = Shape(field);
        Require(object && !shape.is_static && Is(object, shape.owner) && shape.size == sizeof(T) &&
            shape.reference == std::is_same_v<T, Object*>, "Managed field read contract mismatch");
        if constexpr (!std::is_same_v<T, Object*>)
            Require(ScalarName<T>().empty() || ScalarCompatible<T>(api_.v1.il2cpp_field_get_type(field), ScalarName<T>()), "Managed field scalar type mismatch");
        T value{}; api_.v1.il2cpp_field_get_value(object, field, &value);
        if constexpr (std::is_same_v<T, Object*>) Keep(value);
        return value;
    }
    template<class T> T Read(Object* object, std::string_view name, std::string_view type) {
        Require(object != nullptr, "Managed field owner is null");
        return Read<T>(object, Field(api_.v1.il2cpp_object_get_class(object), name, type));
    }
    template<class T> T Static(FieldInfo* field) {
        const auto& shape = Shape(field);
        Require(shape.is_static && shape.size == sizeof(T) && shape.reference == std::is_same_v<T, Object*>, "Managed static field read contract mismatch");
        if constexpr (!std::is_same_v<T, Object*>)
            Require(ScalarName<T>().empty() || ScalarCompatible<T>(api_.v1.il2cpp_field_get_type(field), ScalarName<T>()), "Managed static scalar type mismatch");
        T value{}; api_.v1.il2cpp_field_static_get_value(field, &value);
        if constexpr (std::is_same_v<T, Object*>) Keep(value);
        return value;
    }
    Object* Ref(Object* owner, std::string_view name, std::string_view type = "@ref") {
        return Read<Object*>(owner, name, type);
    }
    template<class T> void Set(Object* object, FieldInfo* field, T value) {
        const auto& shape = Shape(field);
        Require(object && !shape.is_static && Is(object, shape.owner) && !shape.reference && shape.size == sizeof(T), "Managed field write contract mismatch");
        Require(ScalarName<T>().empty() || ScalarCompatible<T>(api_.v1.il2cpp_field_get_type(field), ScalarName<T>()), "Managed field scalar type mismatch");
        api_.il2cpp_field_set_value(object, field, &value);
    }
    template<class T> void Set(Object* object, std::string_view name, std::string_view type, T value) {
        Require(object != nullptr, "Managed field owner is null");
        Set(object, Field(api_.v1.il2cpp_object_get_class(object), name, type), value);
    }
    void SetRef(Object* object, FieldInfo* field, Object* value) {
        const auto& shape = Shape(field);
        Require(object && !shape.is_static && shape.reference && Is(object, shape.owner), "Managed reference field write contract mismatch");
        auto* expected = api_.il2cpp_class_from_type(api_.v1.il2cpp_field_get_type(field));
        Require(!value || Is(value, expected), "Managed reference assignment type mismatch");
        // IL2CPP field_set_value takes the reference directly and performs its write barrier.
        api_.il2cpp_field_set_value(object, field, value);
    }
    Object* FieldBox(Object* object, FieldInfo* field) {
        const auto& shape = Shape(field);
        Require(shape.is_static || (object && Is(object, shape.owner)), "Managed field boxing owner mismatch");
        return Invoke(Method("System.Reflection.FieldInfo", "GetValue", "System.Object", {"System.Object"}),
            ReflectionField(field), {shape.is_static ? nullptr : object});
    }
    Object* FieldBox(Object* object, std::string_view name, std::string_view type) {
        Require(object != nullptr, "Managed field boxing owner is null");
        return FieldBox(object, Field(api_.v1.il2cpp_object_get_class(object), name, type));
    }
    void SetBox(Object* object, FieldInfo* field, Object* boxed) {
        const auto& shape = Shape(field);
        Require(shape.is_static || (object && Is(object, shape.owner)), "Managed field boxing owner mismatch");
        auto* expected = api_.il2cpp_class_from_type(api_.v1.il2cpp_field_get_type(field));
        Require((!boxed && shape.reference) || (boxed && Is(boxed, expected)), "Managed boxed field assignment type mismatch");
        Invoke(Method("System.Reflection.FieldInfo", "SetValue", "System.Void", {"System.Object", "System.Object"}),
            ReflectionField(field), {shape.is_static ? nullptr : object, boxed});
    }
    template<class T> void StaticSet(FieldInfo* field, T value) {
        const auto& shape = Shape(field);
        Require(shape.is_static && !shape.reference && shape.size == sizeof(T), "Managed static write contract mismatch");
        Require(ScalarName<T>().empty() || ScalarCompatible<T>(api_.v1.il2cpp_field_get_type(field), ScalarName<T>()), "Managed static scalar type mismatch");
        SetBox(nullptr, field, Box(value, TypeName(api_.v1.il2cpp_field_get_type(field))));
    }
    std::int32_t Enum(std::string_view type, std::string_view name) {
        auto* cls = Class(type);
        Require(Matches(api_.v1.il2cpp_class_get_type(cls), "@enum32"), "Managed enum is not Int32");
        return Static<std::int32_t>(Field(cls, name, type, true));
    }
    Object* New(ClassInfo* cls, bool construct = true) {
        Require(cls != nullptr, "Managed allocation class is null");
        auto* object = Keep(api_.il2cpp_object_new(cls));
        Require(object != nullptr, "Managed allocation failed");
        if (construct) Invoke(Method(cls, ".ctor", "System.Void"), object);
        return object;
    }
    Object* New(std::string_view type, bool construct = true) { return New(Class(type), construct); }
    Object* String(std::string_view value) {
        Require(api_.il2cpp_string_new_len && value.size() <= UINT32_MAX, "Managed string API unavailable");
        auto* result = Keep(api_.il2cpp_string_new_len(value.data(), static_cast<std::uint32_t>(value.size())));
        Require(result != nullptr, "Managed string allocation failed"); return result;
    }
    Object* SystemType(ClassInfo* type) {
        Require(type != nullptr, "Managed reflection class is null");
        auto* result = Keep(api_.v1.il2cpp_type_get_object(api_.v1.il2cpp_class_get_type(type)));
        Require(result != nullptr, "Managed reflection type unavailable");
        return result;
    }
    Object* SystemType(std::string_view type) { return SystemType(Class(type)); }
    Object* GenericType(std::string_view open_type, std::initializer_list<std::string_view> arguments) {
        auto* open = Invoke(Method("System.Type", "GetType", "System.Type", {"System.String"}, true),
            nullptr, {String(open_type)});
        Require(open != nullptr, "Managed generic definition unavailable: " + std::string(open_type));
        auto* parameters = Array(Class("System.Type"), arguments.size());
        std::size_t index{};
        for (auto argument : arguments) ArraySet(parameters, index++, SystemType(argument));
        auto* result = Invoke(Method("System.Type", "MakeGenericType", "System.Type", {"System.Type[]"}),
            open, {parameters});
        Require(result != nullptr, "Managed generic type construction failed");
        return result;
    }
    Object* NewGeneric(std::string_view open_type, std::initializer_list<std::string_view> arguments) {
        auto* result = Invoke(Method("System.Activator", "CreateInstance", "System.Object", {"System.Type"}, true),
            nullptr, {GenericType(open_type, arguments)});
        Require(result != nullptr, "Managed generic allocation failed");
        return result;
    }
    template<class T> Object* Box(T value, std::string_view type = ScalarName<T>()) {
        static_assert(std::is_trivially_copyable_v<T>);
        Require(!type.empty(), "Boxing requires an explicit managed value type");
        auto* cls = Class(type);
        Require(ScalarName<T>().empty() || ScalarCompatible<T>(api_.v1.il2cpp_class_get_type(cls), ScalarName<T>()),
            "Managed boxed scalar type mismatch");
        auto* result = New(cls, false);
        std::memcpy(Payload(result, sizeof(T)), &value, sizeof(T)); return result;
    }
    Object* Array(ClassInfo* element, std::size_t count) {
        Require(element && count <= 1000000, "Managed array size is invalid");
        auto* value = Keep(api_.il2cpp_array_new(element, count));
        Require(value != nullptr, "Managed array allocation failed"); return value;
    }
    void ArraySet(Object* array, std::size_t index, Object* value) {
        Require(array && api_.v1.il2cpp_array_length && index < api_.v1.il2cpp_array_length(array) && index <= INT32_MAX, "Managed array index is invalid");
        auto i = static_cast<std::int32_t>(index);
        Invoke(Method("System.Array", "SetValue", "System.Void", {"System.Object", "System.Int32"}), array, {value, &i});
    }
    Object* ArrayGet(Object* array, std::size_t index) {
        Require(array && api_.v1.il2cpp_array_length && index < api_.v1.il2cpp_array_length(array) && index <= INT32_MAX, "Managed array index is invalid");
        auto i = static_cast<std::int32_t>(index);
        return Invoke(Method("System.Array", "GetValue", "System.Object", {"System.Int32"}), array, {&i});
    }
    std::vector<Object*> Items(Object* collection, std::size_t maximum = 100000) {
        std::vector<Object*> result;
        if (!collection) return result;
        Keep(collection);
        auto* cls = api_.v1.il2cpp_object_get_class(collection);
        const auto name = TypeName(collection);
        if (name.ends_with("[]")) {
            Require(api_.v1.il2cpp_array_length != nullptr, "Managed array API unavailable");
            const auto count = api_.v1.il2cpp_array_length(collection);
            Require(count <= maximum, "Managed collection exceeds its limit");
            result.reserve(count);
            for (std::uint32_t i{}; i < count; ++i) result.push_back(ArrayGet(collection, i));
            return result;
        }
        if (const auto* values = TryMethod(cls, "get_Values", "@ref")) return Items(Invoke(values, collection), maximum);
        auto* iterator = Invoke(Method("System.Collections.IEnumerable", "GetEnumerator", "System.Collections.IEnumerator"), collection);
        Require(iterator != nullptr, "Managed enumerator is null");
        const auto* next = Method("System.Collections.IEnumerator", "MoveNext", "System.Boolean");
        const auto* current = Method("System.Collections.IEnumerator", "get_Current", "System.Object");
        const auto* dispose = Is(iterator, Class("System.IDisposable"))
            ? Method("System.IDisposable", "Dispose", "System.Void") : nullptr;
        try {
            while (Value<bool>(Invoke(next, iterator))) {
                Require(result.size() < maximum, "Managed collection exceeds its limit");
                result.push_back(Invoke(current, iterator));
            }
        } catch (...) { if (dispose) { try { Invoke(dispose, iterator); } catch (...) {} } throw; }
        if (dispose) Invoke(dispose, iterator);
        return result;
    }
    std::vector<Object*> Keys(Object* dictionary, std::size_t maximum = 100000) {
        if (!dictionary) return {};
        return Items(Invoke(Method(api_.v1.il2cpp_object_get_class(dictionary), "get_Keys", "@ref"), dictionary), maximum);
    }
    std::vector<std::int32_t> Ints(Object* collection, std::size_t maximum = 100000) {
        std::vector<std::int32_t> result;
        for (auto* value : Items(collection, maximum)) result.push_back(Value<std::int32_t>(value));
        return result;
    }
private:
    template<class T> bool ScalarCompatible(const TypeInfo* type, std::string_view expected) const {
        return Matches(type, expected) || (std::is_same_v<T, std::int32_t> && expected == "System.Int32" && Matches(type, "@enum32"));
    }
    Object* ReflectionField(FieldInfo* field) {
        const auto& shape = Shape(field);
        auto* type = Keep(api_.v1.il2cpp_type_get_object(api_.v1.il2cpp_class_get_type(shape.owner)));
        Require(type != nullptr, "Managed declaring type reflection unavailable");
        const auto flags = Enum("System.Reflection.BindingFlags", "DeclaredOnly") |
            Enum("System.Reflection.BindingFlags", "Public") | Enum("System.Reflection.BindingFlags", "NonPublic") |
            Enum("System.Reflection.BindingFlags", shape.is_static ? "Static" : "Instance");
        auto mutable_flags = flags;
        auto* result = Invoke(Method("System.Type", "GetField", "System.Reflection.FieldInfo", {"System.String", "System.Reflection.BindingFlags"}),
            type, {String(shape.name), &mutable_flags});
        Require(result != nullptr, "Managed reflected field unavailable: " + shape.name);
        return result;
    }
    const FieldShape& Shape(FieldInfo* field) const {
        const auto found = cache_.field_shapes.find(field);
        Require(found != cache_.field_shapes.end(), "Managed field was not resolved by this metadata cache");
        return found->second;
    }
    const CabbirdIl2CppApiV2& api_;
    Cache local_cache_;
    Cache& cache_;
    std::vector<CabbirdIl2CppGCHandleV1> owned_;
};

class Root {
public:
    Root(Runtime& runtime, Object* object) : api_(runtime.Api().v1) { Reset(object); }
    Root(const Root&) = delete;
    Root& operator=(const Root&) = delete;
    Root(Root&& other) noexcept : api_(other.api_), handle_(std::exchange(other.handle_, nullptr)) {}
    ~Root() { if (handle_) api_.il2cpp_gchandle_free(handle_); }
    Object* Get() const { return handle_ ? api_.il2cpp_gchandle_get_target(handle_) : nullptr; }
    void Reset(Object* object = nullptr) {
        const auto next = object ? api_.il2cpp_gchandle_new(object, false) : nullptr;
        Require(!object || next, "Managed root unavailable");
        if (handle_) api_.il2cpp_gchandle_free(handle_);
        handle_ = next;
    }
private:
    // with_runtime_v2 supplies a callback-local table. A root can outlive that
    // callback, so retain the function table rather than a reference to it.
    const CabbirdIl2CppApiV1 api_;
    CabbirdIl2CppGCHandleV1 handle_{};
};
} // namespace cabbird::plugins::native
