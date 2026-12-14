#pragma once

#include "luth/core/UUID.h"
#include "luth/core/types/LuthMath.h"
#include "luth/resources/Asset.h"
#include "luth/scene/Entity.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

// Runtime field reflection for components and other scene structs. A TypeInfo lists a struct's fields with
// their JSON key, type and editor hints; every field reads and writes through JSON, which is what scene files,
// the control channel and LuthShot --set exchange. see arch/scene-ecs.md (Component registry).
namespace Luth::Reflect
{
    using json = nlohmann::json;

    enum class FieldType : u8 { Bool, Int, UInt, Float, FloatArray, Vec3, Quat, UUID, Enum, String, EntityRef, Custom };

    enum FieldFlag : u32
    {
        Serialize   = 1u << 0,   // written to and read from scene files
        Edit        = 1u << 1,   // drawn by the generic inspector
        ReadOnly    = 1u << 2,   // drawn disabled; Set from tools still allowed
        Color       = 1u << 3,   // Vec3 holds a scene-linear colour
        Euler       = 1u << 4,   // Quat edited as Euler degrees
        EnumString  = 1u << 5,   // enum stored by name, not by value
        OmitInvalid = 1u << 6,   // invalid UUID / entity is not written
        Union       = 1u << 7,   // visibleIf also gates serialization (inactive union member)
        Runtime     = 1u << 8,   // never serialized (read-back state)
        OmitDefault = 1u << 9,   // a value equal to loadDefault is not written to scene files (editor state has it)
        Default     = Serialize | Edit,
    };

    struct EnumEntry { const char* name; i64 value; };

    struct FieldInfo;
    using GetFn = std::function<json(const FieldInfo&, const void*)>;
    using SetFn = std::function<bool(const FieldInfo&, void*, const json&)>;

    struct FieldInfo
    {
        std::string key;       // JSON key; a dotted key nests ("box.halfExtents")
        std::string label;     // inspector label
        std::string tooltip;
        FieldType   type  = FieldType::Custom;
        u32         flags = Default;
        u32         count = 1;          // FloatArray length
        f32         speed = 0.1f;
        f32         min   = 0.0f;       // min == max: unbounded
        f32         max   = 0.0f;
        f32         resetValue = 0.0f;  // vector widgets' per-axis reset
        AssetType   assetType = AssetType::None;
        std::vector<EnumEntry> enumValues;
        std::function<bool(const void*)> visibleIf;
        json        loadDefault;        // applied when the key is missing on load; null keeps the struct default
        GetFn       get;
        SetFn       set;
        std::function<void(void*, const Entity&)> setEntity;   // EntityRef fields only
        std::function<void(void*)> onSet;                      // after a successful Set (union reseat)


        bool Has(u32 f) const { return (flags & f) != 0; }
        bool Visible(const void* obj) const { return !visibleIf || visibleIf(obj); }
        // Part of the state selected by `include` (Serialize for scene files, Serialize | Edit for editor undo and
        // copy/paste): never read-back state, never an inactive union member.
        bool Included(const void* obj, u32 include) const
        {
            return (flags & include) != 0 && !Has(Runtime) && (!Has(Union) || Visible(obj));
        }

        json Get(const void* obj) const { return get(*this, obj); }
        // onSet fires only when the value actually changed, so re-setting a union tag keeps its members.
        bool Set(void* obj, const json& v) const
        {
            if (!onSet) return set(*this, obj, v);
            const json before = get(*this, obj);
            if (!set(*this, obj, v)) return false;
            if (get(*this, obj) != before) onSet(obj);
            return true;
        }
        // As Set, but resolves an entity reference's UUID through the scene.
        bool Set(void* obj, const json& v, Scene* scene) const;

        const char* EnumName(i64 v) const;
        bool EnumValue(std::string_view name, i64& out) const;
    };

    // ---- JSON codec per C++ type ----
    template<typename T, typename = void> struct Codec;

    template<> struct Codec<bool>
    {
        static constexpr FieldType kType = FieldType::Bool;
        static json To(const FieldInfo&, const bool& v) { return v; }
        static bool From(const FieldInfo&, const json& j, bool& v)
        {
            if (j.is_boolean()) { v = j.get<bool>(); return true; }
            if (j.is_number())  { v = j.get<f64>() != 0.0; return true; }
            if (j.is_string())
            {
                const std::string s = j.get<std::string>();
                if (s == "true" || s == "on" || s == "1")   { v = true;  return true; }
                if (s == "false" || s == "off" || s == "0") { v = false; return true; }
            }
            return false;
        }
    };

    template<typename T>
    struct Codec<T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>>>
    {
        static constexpr FieldType kType = std::is_signed_v<T> ? FieldType::Int : FieldType::UInt;
        static json To(const FieldInfo&, const T& v) { return v; }
        static bool From(const FieldInfo&, const json& j, T& v)
        {
            if (!j.is_number()) return false;
            v = static_cast<T>(j.is_number_float() ? static_cast<i64>(j.get<f64>()) : j.get<i64>());
            return true;
        }
    };

    template<> struct Codec<f32>
    {
        static constexpr FieldType kType = FieldType::Float;
        static json To(const FieldInfo&, const f32& v) { return v; }
        static bool From(const FieldInfo&, const json& j, f32& v)
        {
            if (!j.is_number()) return false;
            v = j.get<f32>();
            return true;
        }
    };

    template<std::size_t N> struct Codec<f32[N]>
    {
        static constexpr FieldType kType = FieldType::FloatArray;
        static json To(const FieldInfo&, const f32 (&v)[N])
        {
            json a = json::array();
            for (std::size_t i = 0; i < N; ++i) a.push_back(v[i]);
            return a;
        }
        // A short array fills the leading entries; a scalar fills them all (legacy single-value fields).
        static bool From(const FieldInfo&, const json& j, f32 (&v)[N])
        {
            if (j.is_number()) { for (auto& x : v) x = j.get<f32>(); return true; }
            if (!j.is_array()) return false;
            for (std::size_t i = 0; i < N && i < j.size(); ++i)
                if (j[i].is_number()) v[i] = j[i].get<f32>();
            return true;
        }
    };

    template<> struct Codec<Vec3>
    {
        static constexpr FieldType kType = FieldType::Vec3;
        static json To(const FieldInfo&, const Vec3& v) { return { v.x, v.y, v.z }; }
        static bool From(const FieldInfo&, const json& j, Vec3& v)
        {
            if (!j.is_array() || j.size() < 3 || !j[0].is_number() || !j[1].is_number() || !j[2].is_number()) return false;
            v = { j[0].get<f32>(), j[1].get<f32>(), j[2].get<f32>() };
            return true;
        }
    };

    // Stored (w, x, y, z) to match glm::quat's constructor. A 3-array sets Euler degrees (tools convenience).
    template<> struct Codec<Quat>
    {
        static constexpr FieldType kType = FieldType::Quat;
        static json To(const FieldInfo&, const Quat& q) { return { q.w, q.x, q.y, q.z }; }
        static bool From(const FieldInfo&, const json& j, Quat& q)
        {
            if (!j.is_array()) return false;
            for (const auto& e : j) if (!e.is_number()) return false;
            if (j.size() >= 4) { q = Quat(j[0].get<f32>(), j[1].get<f32>(), j[2].get<f32>(), j[3].get<f32>()); return true; }
            if (j.size() == 3) { q = Quat(Math::Radians(Vec3(j[0].get<f32>(), j[1].get<f32>(), j[2].get<f32>()))); return true; }
            return false;
        }
    };

    template<> struct Codec<UUID>
    {
        static constexpr FieldType kType = FieldType::UUID;
        static json To(const FieldInfo& f, const UUID& v)
        {
            if (f.Has(OmitInvalid) && !v.IsValid()) return nullptr;
            return v.ToString();
        }
        static bool From(const FieldInfo&, const json& j, UUID& v)
        {
            if (j.is_null()) { v = UUID::Invalid(); return true; }
            if (!j.is_string()) return false;
            v = UUID::FromString(j.get<std::string>());
            return true;
        }
    };

    template<> struct Codec<std::string>
    {
        static constexpr FieldType kType = FieldType::String;
        static json To(const FieldInfo&, const std::string& v) { return v; }
        static bool From(const FieldInfo&, const json& j, std::string& v)
        {
            if (!j.is_string()) return false;
            v = j.get<std::string>();
            return true;
        }
    };

    // Written as the target's UUID. Setting one needs the owning scene, so plain loads defer it (see
    // ComponentRegistry); From only accepts clearing.
    template<> struct Codec<Entity>
    {
        static constexpr FieldType kType = FieldType::EntityRef;
        static json To(const FieldInfo& f, const Entity& e);
        static bool From(const FieldInfo&, const json& j, Entity& e)
        {
            if (!j.is_null()) return false;
            e = Entity{};
            return true;
        }
    };

    template<typename E>
    struct Codec<E, std::enable_if_t<std::is_enum_v<E>>>
    {
        static constexpr FieldType kType = FieldType::Enum;
        static json To(const FieldInfo& f, const E& v)
        {
            const i64 iv = static_cast<i64>(v);
            if (f.Has(EnumString))
                if (const char* n = f.EnumName(iv)) return n;
            if (f.Has(EnumString) && !f.enumValues.empty()) return f.enumValues.front().name;
            return static_cast<i32>(iv);
        }
        static bool From(const FieldInfo& f, const json& j, E& v)
        {
            i64 iv = 0;
            if (j.is_number_integer())  iv = j.get<i64>();
            else if (j.is_string())    { if (!f.EnumValue(j.get<std::string>(), iv)) return false; }
            else return false;
            v = static_cast<E>(iv);
            return true;
        }
    };

    template<auto M> struct MemberOf;
    template<typename C, typename T, T C::*M> struct MemberOf<M> { using Class = C; using Type = T; };

    // ---- Builder ----
    struct TypeInfo
    {
        std::string name;
        std::vector<FieldInfo> fields;

        const FieldInfo* Find(std::string_view key) const;

        // Fields selected by `include` (see FieldInfo::Included). Missing keys keep their value on Load, or take
        // the field's load default when applyDefaults is set.
        json Save(const void* obj, u32 include = Serialize) const;
        void Load(void* obj, const json& j, bool applyDefaults = true, u32 include = Serialize) const;
        json Snapshot(const void* obj) const;                             // every field, for tools
    };

    // Fluent field registration: fields are appended in call order, which is also load order (a union's tag
    // must come before its members) and inspector order.
    template<typename C>
    class TypeBuilder
    {
    public:
        explicit TypeBuilder(TypeInfo& info) : m_Info(info) {}

        template<auto M>
        TypeBuilder& Field(const char* key, const char* label = nullptr, u32 flags = Default)
        {
            using T = typename MemberOf<M>::Type;
            static_assert(std::is_same_v<typename MemberOf<M>::Class, C>, "member of another type");
            FieldInfo& f = Push(key, label, flags, Codec<T>::kType);
            if constexpr (std::is_array_v<T>) f.count = static_cast<u32>(std::extent_v<T>);
            f.get = [](const FieldInfo& fi, const void* o) -> json {
                return Codec<T>::To(fi, static_cast<const C*>(o)->*M);
            };
            f.set = [](const FieldInfo& fi, void* o, const json& j) -> bool {
                return Codec<T>::From(fi, j, static_cast<C*>(o)->*M);
            };
            if constexpr (std::is_same_v<T, Entity>)
                f.setEntity = [](void* o, const Entity& e) { static_cast<C*>(o)->*M = e; };
            return *this;
        }

        // A value reached through accessors (anonymous-struct union members, split UUIDs).
        template<typename T, typename Getter, typename Setter>
        TypeBuilder& Property(const char* key, const char* label, Getter getter, Setter setter, u32 flags = Default)
        {
            FieldInfo& f = Push(key, label, flags, Codec<T>::kType);
            f.get = [getter](const FieldInfo& fi, const void* o) -> json {
                return Codec<T>::To(fi, getter(*static_cast<const C*>(o)));
            };
            f.set = [setter](const FieldInfo& fi, void* o, const json& j) -> bool {
                T v{};
                if (!Codec<T>::From(fi, j, v)) return false;
                setter(*static_cast<C*>(o), v);
                return true;
            };
            return *this;
        }

        // Raw JSON for structured data the inspector draws by hand (animation layers).
        template<typename Getter, typename Setter>
        TypeBuilder& Custom(const char* key, Getter getter, Setter setter, u32 flags = Serialize)
        {
            FieldInfo& f = Push(key, key, flags, FieldType::Custom);
            f.get = [getter](const FieldInfo&, const void* o) -> json { return getter(*static_cast<const C*>(o)); };
            f.set = [setter](const FieldInfo&, void* o, const json& j) -> bool { return setter(*static_cast<C*>(o), j); };
            return *this;
        }

        TypeBuilder& Range(f32 speed, f32 min = 0.0f, f32 max = 0.0f)
        {
            Last().speed = speed; Last().min = min; Last().max = max;
            return *this;
        }
        TypeBuilder& Tooltip(const char* text) { Last().tooltip = text; return *this; }
        TypeBuilder& Reset(f32 v) { Last().resetValue = v; return *this; }
        TypeBuilder& Asset(AssetType t) { Last().assetType = t; return *this; }
        TypeBuilder& Enum(std::initializer_list<EnumEntry> values) { Last().enumValues = values; return *this; }
        TypeBuilder& LoadDefault(json v) { Last().loadDefault = std::move(v); return *this; }

        template<typename Fn>
        TypeBuilder& OnSet(Fn fn)
        {
            Last().onSet = [fn](void* o) { fn(*static_cast<C*>(o)); };
            return *this;
        }

        template<typename Pred>
        TypeBuilder& VisibleIf(Pred pred)
        {
            Last().visibleIf = [pred](const void* o) { return pred(*static_cast<const C*>(o)); };
            return *this;
        }

    private:
        FieldInfo& Push(const char* key, const char* label, u32 flags, FieldType type)
        {
            FieldInfo& f = m_Info.fields.emplace_back();
            f.key   = key;
            f.label = label ? label : key;
            f.flags = flags;
            f.type  = type;
            return f;
        }
        FieldInfo& Last() { return m_Info.fields.back(); }

        TypeInfo& m_Info;
    };

    // Dotted-path helpers over JSON objects ("sky.intensity").
    const json* FindPath(const json& j, std::string_view path);
    void SetPath(json& j, std::string_view path, json value);

    // Scene-level reflected state.
    const TypeInfo& EnvironmentType();
}
