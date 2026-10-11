#include "luthpch.h"
#include "luth/scene/reflection/ComponentRegistry.h"
#include "luth/scene/Scene.h"
#include "luth/scene/Components.h"
#include "luth/resources/AssetManager.h"
#include "luth/renderer/resources/Model.h"
#include "luth/renderer/resources/Skeleton.h"

#include <cctype>

namespace Luth::Reflect
{
    using namespace Component;

    namespace
    {
        bool EqualsNoCase(std::string_view a, std::string_view b)
        {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i)
                if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
                    return false;
            return true;
        }

        template<typename T>
        void Patch(entt::registry& r, entt::entity e)
        {
            if constexpr (!std::is_empty_v<T>)
            {
                if constexpr (requires(T& c) { c.IsDirty = true; }) r.get<T>(e).IsDirty = true;
                r.patch<T>(e);
            }
        }

        template<typename T>
        ComponentInfo& Add(std::vector<ComponentInfo>& out, const char* typeName, const char* key, const char* label,
                           u32 componentFlags = 0)
        {
            ComponentInfo& c = out.emplace_back();
            c.name  = typeName;
            c.key   = key;
            c.label = label;
            c.componentFlags = componentFlags | (std::is_empty_v<T> ? EmptyType : 0u);
            c.typeId = entt::type_hash<T>::value();
            c.has    = [](const entt::registry& r, entt::entity e) { return r.all_of<T>(e); };
            c.remove = [](entt::registry& r, entt::entity e) { r.remove<T>(e); };
            c.patch  = &Patch<T>;
            if constexpr (std::is_empty_v<T>)
            {
                c.get     = [](entt::registry&, entt::entity) -> void* { return nullptr; };
                c.emplace = [](entt::registry& r, entt::entity e) { r.emplace_or_replace<T>(e); };
                c.emplaceFromJson = [](const ComponentInfo&, entt::registry& r, entt::entity e, const json&) {
                    r.emplace_or_replace<T>(e);
                };
            }
            else
            {
                c.get     = [](entt::registry& r, entt::entity e) -> void* { return r.try_get<T>(e); };
                c.emplace = [](entt::registry& r, entt::entity e) { r.emplace_or_replace<T>(e); };
                c.emplaceFromJson = [](const ComponentInfo& info, entt::registry& r, entt::entity e, const json& j) {
                    T value{};
                    info.Load(&value, j);
                    if (info.postLoad) info.postLoad(&value, j, r, e);
                    r.emplace_or_replace<T>(e, std::move(value));
                };
            }
            return c;
        }

        // Legacy records stored animation clips by index into the model's clip list. LoadImmediate blocks, but
        // only for scenes that predate clip UUIDs, once per load.
        UUID ResolveLegacyClip(UUID modelUUID, i32 index, std::shared_ptr<Model>& cache)
        {
            if (index < 0 || !modelUUID.IsValid()) return UUID::Invalid();
            if (!cache) cache = std::dynamic_pointer_cast<Model>(AssetManager::LoadImmediate(modelUUID));
            if (!cache) return UUID::Invalid();
            const auto& uuids = cache->GetAnimationClipUUIDs();
            return (static_cast<u32>(index) < uuids.size()) ? uuids[index] : UUID::Invalid();
        }

        json SaveLayers(const AnimationController& ctrl)
        {
            json layers = json::array();
            for (const auto& layer : ctrl.Layers)
            {
                json lj;
                lj["clipUUID"] = layer.ClipUUID.ToString();
                lj["speed"]    = layer.Speed;
                lj["weight"]   = layer.Weight;
                lj["loop"]     = layer.Loop;
                if (!layer.BoneMask.empty())
                {
                    // Sparse: indices of enabled bones.
                    json mask = json::array();
                    for (u32 i = 0; i < static_cast<u32>(layer.BoneMask.size()); ++i)
                        if (layer.BoneMask[i]) mask.push_back(i);
                    lj["boneMask"] = mask;
                }
                layers.push_back(lj);
            }
            return layers;
        }

        // From .luth files and property.set: a malformed value is rejected whole, the layers stay as they were.
        bool LoadLayers(AnimationController& ctrl, const json& j)
        {
            if (!j.is_array()) return false;
            auto typed = [](const json& lj, const char* key, bool (json::*is)() const) {
                return !lj.contains(key) || (lj[key].*is)();
            };
            std::vector<BlendLayer> layers;
            layers.reserve(j.size());
            for (const auto& lj : j)
            {
                if (!lj.is_object() || !typed(lj, "clipUUID", &json::is_string) || !typed(lj, "speed", &json::is_number)
                    || !typed(lj, "weight", &json::is_number) || !typed(lj, "loop", &json::is_boolean)
                    || !typed(lj, "boneMask", &json::is_array))
                    return false;
                BlendLayer layer;
                layer.ClipUUID = UUID::FromString(lj.value("clipUUID", std::string{}));
                layer.Speed    = lj.value("speed", 1.0f);
                layer.Weight   = lj.value("weight", 1.0f);
                layer.Loop     = lj.value("loop", true);
                if (lj.contains("boneMask"))
                {
                    // Sized from the largest index for now; the full mask is rebuilt once the skeleton is known.
                    for (const auto& idx : lj["boneMask"])
                    {
                        if (!idx.is_number_unsigned()) return false;
                        const u64 b = idx.get<u64>();
                        if (b >= MAX_BONES)
                        {
                            LH_LOG(Scene, warn, "AnimationController: boneMask index {} out of range, dropped", b);
                            continue;
                        }
                        if (b >= layer.BoneMask.size()) layer.BoneMask.resize(size_t(b) + 1, false);
                        layer.BoneMask[size_t(b)] = true;
                    }
                }
                layers.push_back(std::move(layer));
            }
            ctrl.Layers = std::move(layers);
            return true;
        }

        // Registration order is load order: Animation precedes AnimationController (its migration reads the
        // model), Collider precedes RigidBody/CharacterController (physics on_construct wants the shape).
        std::vector<ComponentInfo> BuildRegistry()
        {
            std::vector<ComponentInfo> out;
            out.reserve(20);

            {
                auto& c = Add<Transform>(out, "Transform", "transform", "Transform");
                TypeBuilder<Transform>(c)
                    .Field<&Transform::Position>("position", "Position")
                    .Field<&Transform::Rotation>("rotation", "Rotation").Range(0.5f)
                    .Field<&Transform::Scale>("scale", "Scale");
            }
            {
                auto& c = Add<Camera>(out, "Camera", "camera", "Camera");
                auto persp = [](const Camera& v) { return v.Projection == Camera::ProjectionType::Perspective; };
                auto ortho = [](const Camera& v) { return v.Projection == Camera::ProjectionType::Orthographic; };
                TypeBuilder<Camera>(c)
                    .Field<&Camera::Projection>("projection", "Projection")
                        .Enum({ { "Perspective", 0 }, { "Orthographic", 1 } })
                    .Field<&Camera::VerticalFOV>("verticalFOV", "FOV").Range(0.1f, 1.0f, 180.0f).VisibleIf(persp)
                    .Field<&Camera::NearClip>("nearClip", "Near").Range(0.01f, 0.01f, 10000.0f).VisibleIf(persp)
                    .Field<&Camera::FarClip>("farClip", "Far").Range(0.1f, 0.01f, 100000.0f).VisibleIf(persp)
                    .Field<&Camera::OrthographicSize>("orthographicSize", "Size").Range(0.1f, 0.1f, 100.0f).VisibleIf(ortho)
                    .Field<&Camera::OrthographicNear>("orthographicNear", "Near").Range(0.01f).VisibleIf(ortho)
                    .Field<&Camera::OrthographicFar>("orthographicFar", "Far").Range(0.01f).VisibleIf(ortho)
                    .Field<&Camera::AspectRatio>("aspectRatio", "Aspect", Edit).Range(0.01f, 0.1f, 10.0f);
            }
            {
                auto& c = Add<MeshRenderer>(out, "MeshRenderer", "meshRenderer", "Mesh Renderer");
                TypeBuilder<MeshRenderer>(c)
                    .Field<&MeshRenderer::ModelUUID>("modelUUID", "Model").Asset(AssetType::Model)
                    .Field<&MeshRenderer::MeshIndex>("meshIndex", "Mesh Index")
                    .Field<&MeshRenderer::MaterialUUID>("materialUUID", "Material").Asset(AssetType::Material)
                    .Field<&MeshRenderer::isSkinned>("isSkinned", "Skinned", Serialize | ReadOnly);
            }
            {
                auto& c = Add<Animation>(out, "Animation", "animation", "Animation");
                TypeBuilder<Animation>(c)
                    .Field<&Animation::ModelUUID>("modelUUID", "Model").Asset(AssetType::Model)
                    .Field<&Animation::ClipUUID>("clipUUID", "Clip").Asset(AssetType::Animation)
                    .Field<&Animation::Speed>("speed", "Speed").Range(0.01f, 0.0f, 10.0f)
                    .Field<&Animation::LoopMode>("loopMode", "Loop").Enum({ { "Off", 0 }, { "One", 1 }, { "All", 2 } })
                    .Field<&Animation::Playing>("playing", "Playing").LoadDefault(false)
                    .Field<&Animation::CurrentTime>("currentTime", "Time", Runtime | ReadOnly);
                ComponentBuilder<Animation>(c).PostLoad(
                    [](Animation& a, const json& rec, entt::registry&, entt::entity) {
                        if (!rec.contains("loopMode"))
                            a.LoopMode = rec.value("loop", true) ? AnimationLoopMode::One : AnimationLoopMode::Off;
                        if (!rec.contains("clipUUID") && rec.contains("animationIndex"))
                        {
                            std::shared_ptr<Model> model;
                            a.ClipUUID = ResolveLegacyClip(a.ModelUUID, rec.value("animationIndex", 0), model);
                            LH_LOG(Scene, info, "SceneSerializer: migrated Animation index -> {} for {}",
                                   a.ClipUUID.ToString(), a.ModelUUID.ToString());
                        }
                    });
            }
            {
                auto& c = Add<AnimationController>(out, "AnimationController", "animationController", "Animation Controller");
                TypeBuilder<AnimationController>(c)
                    .Field<&AnimationController::CurrentClipUUID>("currentClipUUID", "Current Clip").Asset(AssetType::Animation)
                    .Field<&AnimationController::ApplyRootMotion>("applyRootMotion", "Root Motion")
                    .Field<&AnimationController::DefaultTransitionDuration>("defaultTransitionDuration", "Transition (s)")
                        .Range(0.01f, 0.0f, 5.0f)
                    .Custom("layers", &SaveLayers, &LoadLayers);
                ComponentBuilder<AnimationController>(c).PostLoad(
                    [](AnimationController& ctrl, const json& rec, entt::registry& r, entt::entity e) {
                        const bool legacyCurrent = !rec.contains("currentClipUUID") && rec.contains("currentClipIndex");
                        bool legacyLayers = false;
                        if (rec.contains("layers"))
                            for (const auto& lj : rec["layers"])
                                legacyLayers |= !lj.contains("clipUUID") && lj.contains("clipIndex");
                        if (!legacyCurrent && !legacyLayers) return;

                        const Animation* anim = r.try_get<Animation>(e);
                        const UUID modelUUID = anim ? anim->ModelUUID : UUID::Invalid();
                        std::shared_ptr<Model> model;
                        if (legacyCurrent)
                            ctrl.CurrentClipUUID = ResolveLegacyClip(modelUUID, rec.value("currentClipIndex", -1), model);
                        const json layers = rec.value("layers", json::array());
                        for (std::size_t i = 0; i < layers.size() && i < ctrl.Layers.size(); ++i)
                            if (!layers[i].contains("clipUUID") && layers[i].contains("clipIndex"))
                                ctrl.Layers[i].ClipUUID = ResolveLegacyClip(modelUUID, layers[i].value("clipIndex", -1), model);
                    });
            }
            {
                auto& c = Add<BoneAttachment>(out, "BoneAttachment", "boneAttachment", "Bone Attachment");
                TypeBuilder<BoneAttachment>(c)
                    .Field<&BoneAttachment::TargetEntity>("targetUUID", "Target", Default | OmitInvalid)
                    .Field<&BoneAttachment::BoneName>("boneName", "Bone")
                    .Field<&BoneAttachment::LocalOffset>("localOffset", "Offset")
                    .Field<&BoneAttachment::LocalRotation>("localRotation", "Rotation").Range(0.5f);
            }
            {
                auto& c = Add<DirectionalLight>(out, "DirectionalLight", "directionalLight", "Directional Light");
                TypeBuilder<DirectionalLight>(c)
                    .Field<&DirectionalLight::Color>("color", "Color", Default | Color)
                    .Field<&DirectionalLight::Intensity>("intensity", "Illuminance (lux)").Range(50.0f, 0.0f, 2.0e5f)
                        .LoadDefault(1.0f)
                    .Field<&DirectionalLight::CastShadows>("castShadows", "Cast Shadows")
                    .Field<&DirectionalLight::RtOriginEpsilon>("rtOriginEpsilon", "RT Origin Epsilon").Range(0.0001f, 0.0f, 0.01f)
                    .Field<&DirectionalLight::RtNormalEpsilon>("rtNormalEpsilon", "RT Normal Epsilon").Range(0.001f, 0.0f, 0.5f)
                    .Field<&DirectionalLight::VolumetricScattering>("volumetricScattering", "Volumetric Scattering").Range(0.01f, 0.0f, 100.0f);
            }
            {
                auto& c = Add<PointLight>(out, "PointLight", "pointLight", "Point Light");
                TypeBuilder<PointLight>(c)
                    .Field<&PointLight::Color>("color", "Color", Default | Color)
                    .Field<&PointLight::Intensity>("intensity", "Intensity (cd)").Range(50.0f, 0.0f, 1.0e7f).LoadDefault(1.0f)
                    .Field<&PointLight::Range>("range", "Range").Range(0.1f, 0.0f, 10000.0f)
                    .Field<&PointLight::Radius>("radius", "Radius (m)").Range(0.01f, 0.0f, 100.0f)
                    .Field<&PointLight::CastShadows>("castShadows", "Cast Shadows")
                    .Field<&PointLight::VolumetricScattering>("volumetricScattering", "Volumetric Scattering").Range(0.01f, 0.0f, 100.0f);
            }
            {
                auto& c = Add<SpotLight>(out, "SpotLight", "spotLight", "Spot Light");
                TypeBuilder<SpotLight>(c)
                    .Field<&SpotLight::Color>("color", "Color", Default | Color)
                    .Field<&SpotLight::Intensity>("intensity", "Intensity (cd)").Range(50.0f, 0.0f, 1.0e7f).LoadDefault(1.0f)
                    .Field<&SpotLight::Range>("range", "Range").Range(0.1f, 0.0f, 10000.0f)
                    .Field<&SpotLight::InnerConeAngleDeg>("innerCone", "Inner Cone").Range(0.5f, 0.0f, 89.9f)
                    .Field<&SpotLight::OuterConeAngleDeg>("outerCone", "Outer Cone").Range(0.5f, 0.0f, 89.9f)
                    .Field<&SpotLight::Radius>("radius", "Radius (m)").Range(0.01f, 0.0f, 100.0f)
                    .Field<&SpotLight::CastShadows>("castShadows", "Cast Shadows")
                    .Field<&SpotLight::VolumetricScattering>("volumetricScattering", "Volumetric Scattering").Range(0.01f, 0.0f, 100.0f);
            }
            {
                auto& c = Add<AreaLight>(out, "AreaLight", "areaLight", "Area Light");
                auto rect = [](const AreaLight& l) { return l.shape == AreaLight::Shape::Rect; };
                auto disk = [](const AreaLight& l) { return l.shape == AreaLight::Shape::Disk; };
                TypeBuilder<AreaLight>(c)
                    .Field<&AreaLight::shape>("shape", "Shape", Default | EnumString)
                        .Enum({ { "Rect", 0 }, { "Disk", 1 } })
                    .Field<&AreaLight::Color>("color", "Color", Default | Color)
                    .Field<&AreaLight::Intensity>("intensity", "Luminance (nits)").Range(50.0f, 0.0f, 1.0e8f).LoadDefault(1.0f)
                    .Field<&AreaLight::Width>("width", "Width (m)").Range(0.01f, 0.001f, 1000.0f).VisibleIf(rect)
                    .Field<&AreaLight::Height>("height", "Height (m)").Range(0.01f, 0.001f, 1000.0f).VisibleIf(rect)
                    .Field<&AreaLight::Radius>("radius", "Radius (m)").Range(0.01f, 0.001f, 1000.0f).VisibleIf(disk)
                    .Field<&AreaLight::Range>("range", "Range").Range(0.1f, 0.0f, 10000.0f)
                    .Field<&AreaLight::CastShadows>("castShadows", "Cast Shadows")
                    .Field<&AreaLight::VolumetricScattering>("volumetricScattering", "Volumetric Scattering").Range(0.01f, 0.0f, 100.0f);
            }
            {
                auto& c = Add<FogVolume>(out, "FogVolume", "fogVolume", "Fog Volume");
                auto box    = [](const FogVolume& f) { return f.type == FogVolume::Type::Box; };
                auto sphere = [](const FogVolume& f) { return f.type == FogVolume::Type::Sphere; };
                TypeBuilder<FogVolume>(c)
                    .Field<&FogVolume::type>("type", "Type", Default | EnumString)
                        .Enum({ { "Box", 0 }, { "Sphere", 1 } })
                        .OnSet([](FogVolume& f) {
                            if (f.type == FogVolume::Type::Box) f.halfExtents = Vec3(2.0f);
                            else                                f.radius = 2.0f;
                        })
                    .Field<&FogVolume::localOffset>("localOffset", "Local Offset")
                    .Field<&FogVolume::localRotation>("localRotation", "Local Rotation", Default | Euler)
                    .Field<&FogVolume::halfExtents>("box.halfExtents", "Half Extents", Default | Union)
                        .Range(0.05f).Reset(2.0f).VisibleIf(box)
                    .Field<&FogVolume::radius>("sphere.radius", "Radius", Default | Union)
                        .Range(0.05f, 0.01f, 1000.0f).VisibleIf(sphere)
                    .Field<&FogVolume::color>("color", "Color", Default | Color)
                    .Field<&FogVolume::density>("density", "Density").Range(0.01f, 0.0f, 100.0f)
                    .Field<&FogVolume::falloffStart>("falloffStart", "Falloff Start").Range(0.01f, 0.0f, 1.0f)
                    .Field<&FogVolume::falloffEnd>("falloffEnd", "Falloff End").Range(0.01f, 0.0f, 1.0f)
                    .Field<&FogVolume::affectsAmbient>("affectsAmbient", "Affects Ambient");
            }
            {
                auto& c = Add<Wind>(out, "Wind", "wind", "Wind");
                auto overridden = [](const Wind& w) { return w.useDirectionOverride; };
                TypeBuilder<Wind>(c)
                    .Field<&Wind::enabled>("enabled", "Enabled")
                    .Field<&Wind::strengthMultiplier>("strengthMultiplier", "Strength Mult").Range(0.01f, 0.0f, 8.0f)
                    .Field<&Wind::phaseOffset>("phaseOffset", "Phase Offset").Range(0.05f)
                        .Tooltip("De-syncs distinct deformable meshes that share the global wind.")
                    .Field<&Wind::gustMultiplier>("gustMultiplier", "Gust Mult").Range(0.01f, 0.0f, 8.0f)
                    .Field<&Wind::detailMultiplier>("detailMultiplier", "Detail Mult").Range(0.01f, 0.0f, 8.0f)
                    .Field<&Wind::useDirectionOverride>("useDirectionOverride", "Direction Override")
                    .Field<&Wind::directionOverride>("directionOverride", "Override Dir").Range(0.05f).VisibleIf(overridden)
                        .Tooltip("Per-mesh wind axis. Only meaningful for single-instance meshes\n(shared meshes are last-writer-wins).")
                    .Field<&Wind::overrideIsWorldSpace>("overrideIsWorldSpace", "Override Is World").VisibleIf(overridden)
                        .Tooltip("On = world-space (transformed into object space).\nOff = the override is already in the mesh's object space.");
            }
            {
                auto& c = Add<Collider>(out, "Collider", "collider", "Collider");
                using CT = Collider::Type;
                auto is = [](CT t) { return [t](const Collider& v) { return v.type == t; }; };
                auto meshy = [](const Collider& v) { return v.type == CT::ConvexHullRef || v.type == CT::MeshRef; };
                TypeBuilder<Collider>(c)
                    .Field<&Collider::type>("type", "Type", Default | EnumString)
                        .Enum({ { "Box", 0 }, { "Sphere", 1 }, { "Capsule", 2 }, { "ConvexHullRef", 3 }, { "MeshRef", 4 } })
                        .OnSet([](Collider& v) {
                            // A new tag reseats the union with that shape's defaults.
                            switch (v.type)
                            {
                                case CT::Box:     v.boxHalfExtents = Vec3(0.5f); break;
                                case CT::Sphere:  v.sphereRadius = 0.5f; break;
                                case CT::Capsule: v.capsule.radius = 0.5f; v.capsule.halfHeight = 0.5f; break;
                                default:          v.meshRef.modelHi = 0; v.meshRef.modelLo = 0; v.meshRef.meshIndex = 0; break;
                            }
                        })
                    .Field<&Collider::localOffset>("localOffset", "Local Offset")
                    .Field<&Collider::localRotation>("localRotation", "Local Rotation", Default | Euler)
                    .Field<&Collider::boxHalfExtents>("box.halfExtents", "Half Extents", Default | Union)
                        .Range(0.05f).Reset(0.5f).VisibleIf(is(CT::Box))
                    .Field<&Collider::sphereRadius>("sphere.radius", "Radius", Default | Union)
                        .Range(0.05f, 0.01f, 1000.0f).VisibleIf(is(CT::Sphere))
                    .Property<f32>("capsule.radius", "Radius",
                        [](const Collider& v) { return v.capsule.radius; },
                        [](Collider& v, f32 x) { v.capsule.radius = x; }, Default | Union)
                        .Range(0.05f, 0.01f, 1000.0f).VisibleIf(is(CT::Capsule))
                    .Property<f32>("capsule.halfHeight", "Half Height",
                        [](const Collider& v) { return v.capsule.halfHeight; },
                        [](Collider& v, f32 x) { v.capsule.halfHeight = x; }, Default | Union)
                        .Range(0.05f, 0.01f, 1000.0f).VisibleIf(is(CT::Capsule))
                    .Property<UUID>("meshRef.modelUUID", "Model",
                        [](const Collider& v) { return UUID(v.meshRef.modelHi, v.meshRef.modelLo); },
                        [](Collider& v, UUID id) { v.meshRef.modelHi = id.GetHalf0(); v.meshRef.modelLo = id.GetHalf1(); },
                        Default | Union)
                        .Asset(AssetType::Model).VisibleIf(meshy)
                    .Property<u32>("meshRef.meshIndex", "Mesh Index",
                        [](const Collider& v) { return v.meshRef.meshIndex; },
                        [](Collider& v, u32 x) { v.meshRef.meshIndex = x; }, Default | Union)
                        .Range(1.0f, 0.0f, 64.0f).VisibleIf(meshy);
            }
            {
                auto& c = Add<RigidBody>(out, "RigidBody", "rigidBody", "Rigid Body");
                TypeBuilder<RigidBody>(c)
                    .Field<&RigidBody::motion>("motion", "Motion", Default | EnumString)
                        .Enum({ { "Static", 0 }, { "Kinematic", 1 }, { "Dynamic", 2 } })
                    .Field<&RigidBody::motionQuality>("motionQuality", "Motion Quality", Default | EnumString)
                        .Enum({ { "Discrete", 0 }, { "LinearCast", 1 } })
                    .Field<&RigidBody::layer>("layer", "Layer").Range(1.0f, 0.0f, 255.0f)
                    .Field<&RigidBody::isSensor>("isSensor", "Is Sensor")
                    .Field<&RigidBody::startActive>("startActive", "Start Active")
                    .Field<&RigidBody::mass>("mass", "Mass").Range(0.1f, 0.0f, 10000.0f)
                    .Field<&RigidBody::linearVelocity>("linearVelocity", "Linear Velocity")
                    .Field<&RigidBody::angularVelocity>("angularVelocity", "Angular Velocity")
                    .Field<&RigidBody::gravityFactor>("gravityFactor", "Gravity Factor").Range(0.01f, -10.0f, 10.0f)
                    .Field<&RigidBody::linearDamping>("linearDamping", "Linear Damping").Range(0.01f, 0.0f, 10.0f)
                    .Field<&RigidBody::angularDamping>("angularDamping", "Angular Damping").Range(0.01f, 0.0f, 10.0f)
                    .Field<&RigidBody::materialUUID>("materialUUID", "Physics Material").Asset(AssetType::PhysicsMaterial);
            }
            {
                auto& c = Add<CharacterController>(out, "CharacterController", "characterController", "Character Controller");
                TypeBuilder<CharacterController>(c)
                    .Field<&CharacterController::maxSlopeAngleDeg>("maxSlopeAngleDeg", "Max Slope (deg)").Range(0.5f, 0.0f, 90.0f)
                    .Field<&CharacterController::mass>("mass", "Mass").Range(0.5f, 0.1f, 10000.0f)
                    .Field<&CharacterController::maxStrength>("maxStrength", "Max Strength").Range(0.5f, 0.0f, 10000.0f)
                    .Field<&CharacterController::characterPadding>("characterPadding", "Character Padding").Range(0.001f, 0.001f, 0.5f)
                    .Field<&CharacterController::predictiveContactDistance>("predictiveContactDistance", "Predictive Contact")
                        .Range(0.005f, 0.01f, 1.0f)
                    .Field<&CharacterController::penetrationRecoverySpeed>("penetrationRecoverySpeed", "Penetration Recovery")
                        .Range(0.01f, 0.0f, 1.0f)
                    .Field<&CharacterController::layer>("layer", "Layer").Range(1.0f, 0.0f, 255.0f)
                    .Field<&CharacterController::gravityFactor>("gravityFactor", "Gravity Factor").Range(0.01f, -10.0f, 10.0f)
                    .Field<&CharacterController::moveSpeed>("moveSpeed", "Move Speed").Range(0.1f, 0.0f, 50.0f)
                    .Field<&CharacterController::jumpSpeed>("jumpSpeed", "Jump Speed").Range(0.1f, 0.0f, 50.0f)
                    .Field<&CharacterController::groundState>("groundState", "Ground State", Runtime | Edit | ReadOnly)
                        .Enum({ { "OnGround", 0 }, { "OnSteepGround", 1 }, { "NotSupported", 2 }, { "InAir", 3 } })
                    .Field<&CharacterController::currentVelocity>("currentVelocity", "Velocity", Runtime | Edit | ReadOnly);
            }

            Add<Bone>(out, "Bone", "bone", "Bone", HeaderOnly);
            Add<Disabled>(out, "Disabled", "disabled", "Disabled", HeaderOnly);
            return out;
        }

        const std::vector<ComponentInfo>& Registry()
        {
            static const std::vector<ComponentInfo> s_Registry = BuildRegistry();
            return s_Registry;
        }
    }

    bool ComponentInfo::Matches(std::string_view n) const
    {
        return EqualsNoCase(n, name) || EqualsNoCase(n, key) || EqualsNoCase(n, label);
    }

    std::span<const ComponentInfo> ComponentRegistry::All() { return Registry(); }

    const ComponentInfo* ComponentRegistry::Find(std::string_view n)
    {
        for (const auto& c : Registry())
            if (c.Matches(n)) return &c;
        return nullptr;
    }

    const ComponentInfo* ComponentRegistry::FindById(entt::id_type id)
    {
        for (const auto& c : Registry())
            if (c.typeId == id) return &c;
        return nullptr;
    }

    void ComponentRegistry::CollectRefs(const ComponentInfo& info, const json& rec, entt::entity owner,
                                        std::vector<PendingRef>& out)
    {
        for (const auto& f : info.fields)
        {
            if (f.type != FieldType::EntityRef || !f.Has(Serialize)) continue;
            const json* v = FindPath(rec, f.key);
            if (v && v->is_string() && !v->get<std::string>().empty())
                out.push_back({ owner, &info, &f, *v });
        }
    }

    bool ComponentRegistry::Apply(Scene& scene, entt::entity e, const ComponentInfo& info, const json& values)
    {
        entt::registry& r = scene.Registry();
        if (!r.valid(e) || !info.has(r, e)) return false;
        if (void* comp = info.get(r, e))
        {
            info.Load(comp, values, /*applyDefaults=*/false, ComponentInfo::k_EditState);
            for (const auto& f : info.fields)
                if (f.type == FieldType::EntityRef)
                    if (const json* v = FindPath(values, f.key)) f.Set(comp, *v, &scene);
        }
        info.patch(r, e);
        return true;
    }

    void ComponentRegistry::ResolveRef(Scene& scene, const PendingRef& ref, Entity target)
    {
        void* comp = ref.comp->get(scene.Registry(), ref.owner);
        if (comp && ref.field->setEntity) ref.field->setEntity(comp, target);
    }
}
