#pragma once

#include "native_runtime.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <vector>

// Kibo/Farm damage-element behavior, expressed only through verified public
// IL2CPP metadata. Game configuration IDs are supplied by each package Profile.
namespace cabbird::plugins::native_aura {
struct Compatibility {
    std::uint32_t elementId{}, formulaId{}, blockedPetId{}, blockedConfigId{};
    // Pet table rarity (TDPet.petrare) from which a species is protected like a variant; 0 disables.
    std::uint32_t rarePetRarity{};
};
struct Options {
    float radius{25};
    std::uint32_t targets{8}, maxHits{8};
    bool includeShiny{}, includeColorful{}, avoidMimics{};
    // Hold every hit target at 0.01% HP with the game's own HP lock instead of killing it.
    bool keepHp{};
    // Gambler's Life additions: scanAll ignores the radius, includeBoss admits
    // KiBoBoss, rareOnly selects shiny/variant and special-species targets, and
    // holdLocks keeps HP locks from another pass alive.
    bool scanAll{}, includeBoss{}, rareOnly{}, holdLocks{};
    // Hard cap on entity invocations in one pass (0 = unlimited). Keeps a pass
    // from stalling the game thread when many monsters are loaded.
    std::uint64_t hitBudget{};
    // HP lock floors in 1/10000 of maximum HP. 1 = 0.01% (about one hit point on
    // a 5,000 pool); 100 = 1% for protected species such as 星云伊欧.
    std::int32_t keepPercent{1}, speciesKeepPercent{100};
};
struct Result {
    std::uint64_t hits{}, kills{}, weakened{}, rareFound{}, rareLost{}, shinySkipped{};
    std::int32_t debugId{};
    double debugHp{}, debugBase{}, debugHpAfter{};
    std::vector<std::string> protectedNames;
    struct Sighting {
        std::int32_t id{};
        float x{}, y{}, z{}, distance{};
        bool species{};
        std::string name;
    };
    std::vector<Sighting> sightings;
    std::string error;
};

class Aura final {
    using Runtime = native::Runtime;
    using Object = CabbirdIl2CppObjectV1;
    using Method = CabbirdMethodInfoV1;
    using Class = CabbirdIl2CppClassV1;
    static constexpr const char* kWorld = "Lens.Gameplay.Modules.BigWorld.";
    static constexpr const char* kHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
    static constexpr const char* kData = "Lens.Gameplay.Modules.BigWorld.BaseData";
    static constexpr const char* kAlive = "Lens.Gameplay.Modules.BigWorld.AliveData";
    static constexpr const char* kManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
    static constexpr const char* kElement = "Lens.Gameplay.Modules.BigWorld.DamageElement";
    struct Identity {
        std::int32_t id{}, version{};
        std::uint32_t index{};
        std::uint64_t uuid{};
        bool operator==(const Identity&) const = default;
        bool operator<(const Identity& other) const {
            return std::tie(id,version,index,uuid) < std::tie(other.id,other.version,other.index,other.uuid);
        }
    };
    struct Health { float hp{}, total{}; std::int32_t index{}; };
    struct Candidate { Identity identity; double squared{}; };
    struct Vec3 { float x{},y{},z{}; };
    struct SelectedTarget { std::int32_t id{};std::uint64_t uuid{}; };
    struct PendingReturn { CabbirdIl2CppGCHandleV1 handle{};std::int32_t version{};std::uint32_t index{}; };
public:
    void Configure(Compatibility value) {
        native::Require(value.elementId && value.elementId <= INT32_MAX && value.formulaId && value.formulaId <= INT32_MAX &&
            value.blockedPetId <= INT32_MAX && value.blockedConfigId <= INT32_MAX && value.rarePetRarity <= INT32_MAX,
            "Native aura configuration is unavailable");
        compatibility_ = value;
        rareByConfig_.clear();
        petByConfig_.clear();
    }
    // Explicit protection list from the package Profile, independent of petrare.
    void ProtectPets(std::span<const std::uint32_t> pets) {
        protectedPets_ = {pets.begin(),pets.end()};
    }
    bool Owned() const noexcept { return !pendingReturns_.empty() || !locks_.empty(); }
    Result Pass(const CabbirdIl2CppApiV2& api,const Options& options) {
        return PassSelected(api,options,{});
    }
    Result HitTarget(const CabbirdIl2CppApiV2& api,std::int32_t entityId,std::uint64_t expectedUuid,
                     bool includeRare=false,std::uint32_t maxHits=1) {
        native::Require(entityId>0,"Native aura target identity is invalid");
        return PassSelected(api,{200,1,maxHits,includeRare,includeRare,true},SelectedTarget{entityId,expectedUuid});
    }
    void Stop(const CabbirdIl2CppApiV2& api) {
        if (pendingReturns_.empty() && locks_.empty()) { recent_.clear(); return; }
        Runtime r(api,&cache_);Drain(r);Unlock(r);recent_.clear();
    }
    // Hits the given entities until they die, without the monster, camp or rarity filters of a pass.
    // The caller decides which entities are valid opponents.
    Result Strike(const CabbirdIl2CppApiV2& api,std::span<const std::int32_t> entityIds,std::uint32_t maxHits) {
        native::Require(compatibility_.elementId && compatibility_.formulaId,"Native aura has no package configuration");
        native::Require(maxHits>=1 && maxHits<=64,"Native aura options are invalid");
        Runtime r(api,&cache_);
        Drain(r);
        Result result;
        auto* me = r.Invoke(r.Method(kManager,"get_ControllingHeroEntity",kHandle,{},true));
        auto* self = Data(r,me);
        if (!self) return result;
        BindEnums(r);
        const auto kit = Prepare(r);
        if (!kit) return result;
        for (const auto id:entityIds) {
            try {
                auto* handle = Lookup(r,id);
                auto* data = Data(r,handle);
                if (!data || !Alive(r,data,id)) continue;
                const auto hp=Hp(r,data).hp;
                if (hp<=0) continue;
                if (result.debugId==0) { result.debugId=id; result.debugHp=hp; }
                const auto base=Hit(r,me,self,handle,kit->damageType,kit->config,kit->source,kit->collision,kit->formula,0);
                if (result.debugBase==0 && base>0) result.debugBase=base;
                ++result.hits;
                const double estimated=base>0?std::ceil((static_cast<double>(hp)+1)/base*1.5)+1:maxHits;
                const auto wanted=static_cast<std::uint32_t>(std::clamp(estimated,1.0,static_cast<double>(maxHits)));
                for (std::uint32_t hit=2;hit<=wanted;++hit) {
                    auto* next = Lookup(r,id);
                    auto* nextData = Data(r,next);
                    if (!nextData || !Alive(r,nextData,id) || Hp(r,nextData).hp<=0) break;
                    Hit(r,me,self,next,kit->damageType,kit->config,kit->source,kit->collision,kit->formula,hit);
                    ++result.hits;
                }
                auto* after = Data(r,Lookup(r,id));
                if (!after || !Alive(r,after,id)) ++result.kills;
                if (result.debugId==id && after!=nullptr) result.debugHpAfter=Hp(r,after).hp;
            } catch (const std::exception& error) { FirstError(result,error.what()); }
        }
        return result;
    }
private:
    struct Kit { Object *config{},*formula{},*source{},*collision{},*damageType{}; };
    struct HpLock { std::int32_t id{}; bool total{}; };
    std::optional<Kit> Prepare(Runtime& r) {
        auto elementId = static_cast<std::int32_t>(compatibility_.elementId);
        auto* config = r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.SkillConfigManager","GetElement",
            "Azur.Core.MMap.ConfigObject",{"System.Int32"},true),nullptr,{&elementId});
        if (!config || !Get<bool>(r,config,"isValid","System.Boolean")) return {};
        auto* formulaData = r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.BattleConfigManager","get_elementFormulaConfig",
            "Lens.Gameplay.Modules.BigWorld.Config.ElementFormulaData",{},true));
        auto formulaId = static_cast<std::int32_t>(compatibility_.formulaId);
        auto* formula = formulaData?r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.Config.ElementFormulaData","GetId",
            "Lens.Gameplay.Modules.BigWorld.Config.TElement_formula",{"System.Int32"}),formulaData,{&formulaId}):nullptr;
        auto* source = StaticBox(r,"Lens.Gameplay.Modules.BigWorld.SkillSourceStruct","s_default",
            "Lens.Gameplay.Modules.BigWorld.SkillSourceStruct",true);
        auto* defaults = StaticBox(r,"Lens.Gameplay.Modules.BigWorld.AddElementStruct","DEFAULT",
            "Lens.Gameplay.Modules.BigWorld.AddElementStruct");
        auto* collision = FieldBox(r,defaults,"collisionInfo","Lens.Gameplay.Modules.BigWorld.CollisionInfo");
        const auto& api = r.Api();
        auto* damageType = r.Keep(api.v1.il2cpp_type_get_object(api.v1.il2cpp_class_get_type(const_cast<Class*>(r.Class(kElement)))));
        native::Require(damageType!=nullptr,"Damage element runtime type is unavailable");
        return Kit{config,formula,source,collision,damageType};
    }
    static Object* HpProperty(Runtime& r,Object* data) {
        auto* property = Property(r,data,"aliveProperty","Lens.Gameplay.Modules.BigWorld.AliveProperty");
        native::Require(property!=nullptr,"Aura alive property is unavailable");
        return property;
    }
    // A multi-bar enemy is locked on its total HP; a bar lock would hold the first bar forever.
    static bool MultiBar(Runtime& r,Object* data) { return Get<std::int32_t>(r,HpProperty(r,data),"hpCount","System.Int32")>1; }
    static float KeptHp(Runtime& r,Object* data,std::int32_t percent) {
        auto* property=HpProperty(r,data);
        const auto maximum=FloatProperty(r,property,Get<std::int32_t>(r,property,"hpCount","System.Int32")>1?"totalMaxHp":"maxHp");
        return std::ceil(maximum*percent/10000.0f);
    }
    // HP compared with the kept HP: a total lock holds the HP of all bars, not the current bar.
    static float Left(const Health& health,bool total) { return total?health.total:health.hp; }
    float Lock(Runtime& r,Object* data,const Identity& identity,std::int32_t percent) {
        auto* property=HpProperty(r,data);
        const bool total=MultiBar(r,data);
        auto found=locks_.find(identity);
        if (found!=locks_.end() && found->second.total!=total) {
            r.Invoke(r.Method(ClassOf(r,property),"RemoveLockHpData","System.Void",{"System.Int32"}),property,{&found->second.id});
            locks_.erase(found);found=locks_.end();
        }
        if (found==locks_.end()) {
            std::int32_t lower=percent,upper=10000;bool lockTotal=total;
            const auto id=r.Value<std::int32_t>(r.Invoke(r.Method(ClassOf(r,property),"AddLockHpData","System.Int32",
                {"System.Int32","System.Int32","System.Boolean"}),property,{&lower,&upper,&lockTotal}));
            locks_[identity]={id,total};
        }
        return KeptHp(r,data,percent);
    }
    // Every lock is removed even when one target fails; the first failure is reported.
    void Unlock(Runtime& r) {
        std::exception_ptr first;
        for (auto it=locks_.begin();it!=locks_.end();it=locks_.erase(it)) {
            try {
                auto* data=Data(r,Lookup(r,it->first.id));
                if (!data || Identify(r,data)!=it->first) continue;
                auto* property=HpProperty(r,data);
                r.Invoke(r.Method(ClassOf(r,property),"RemoveLockHpData","System.Void",{"System.Int32"}),property,{&it->second.id});
            } catch (...) { if (!first) first=std::current_exception(); }
        }
        if (first) std::rethrow_exception(first);
    }
    static Object* Row(Runtime& r,const char* table,const char* row,std::int32_t id) {
        bool errors{};
        auto* value=r.Invoke(r.Method(table,"GetData",row,{"System.Int32","System.Boolean"},true),nullptr,{&id,&errors});
        return value && Read<std::int32_t>(r,value,"rowOffset","System.Int32")>0 ? value : nullptr;
    }
    static std::int32_t RowInt(Runtime& r,Object* row,const char* name) {
        return row?Get<std::int32_t>(r,row,name,"System.Int32"):0;
    }
    // Rare species (星云伊欧, 绒心布里尼 ...) carry neither shiny nor variant flags; the pet table
    // rarity is the only mark, reached from the monster config through the enemy tables.
    std::int32_t PetId(Runtime& r,Object* data) {
        const auto config=Get<std::int32_t>(r,data,"configId","System.Int32");
        if (const auto found=petByConfig_.find(config);found!=petByConfig_.end()) return found->second;
        std::int32_t pet{};
        std::string type;
        if (const auto* get=OptionalGetter(r,data,"config",type)) {
            if (auto* value=r.Invoke(get,data)) if (const auto* id=r.TryMethod(ClassOf(r,value),"get_petId","System.Int32"))
                pet=r.Value<std::int32_t>(r.Invoke(id,value));
        }
        if (pet<=0 && config>0) {
            auto* enemy=Row(r,"Azur.Gameplay.Table.TDEnemyTable","Azur.Gameplay.Table.TDEnemy",config);
            if (!enemy) {
                const auto enemyId=RowInt(r,Row(r,"Azur.Gameplay.Table.TDEnemyPackTable","Azur.Gameplay.Table.TDEnemyPack",config),"enemyId");
                if (enemyId>0) enemy=Row(r,"Azur.Gameplay.Table.TDEnemyTable","Azur.Gameplay.Table.TDEnemy",enemyId);
            }
            pet=RowInt(r,enemy,"petId");
        }
        if (config>0) petByConfig_[config]=pet;
        return pet;
    }
    bool Rare(Runtime& r,Object* data) {
        const auto config=Get<std::int32_t>(r,data,"configId","System.Int32");
        if (const auto found=rareByConfig_.find(config);found!=rareByConfig_.end()) return found->second;
        const auto pet=PetId(r,data);
        const bool rare=pet>0 && RowInt(r,Row(r,"Azur.Gameplay.Table.TDPetTable","Azur.Gameplay.Table.TDPet",pet),"petrare")>=
            static_cast<std::int32_t>(compatibility_.rarePetRarity);
        if (config>0) rareByConfig_[config]=rare;
        return rare;
    }
    // Protected species such as 星云伊欧 / 绒心布里尼: never killed, only weakened.
    bool Species(Runtime& r,Object* data) {
        if (compatibility_.rarePetRarity && Rare(r,data)) return true;
        if (protectedPets_.empty()) return false;
        const auto pet=PetId(r,data);
        return pet>0 && protectedPets_.contains(pet);
    }
    static std::string Label(Runtime& r,Object* data) {
        return r.View().ReadString(Property(r,data,"configName","System.String")).value_or(std::string{});
    }
    Result PassSelected(const CabbirdIl2CppApiV2& api,const Options& options,std::optional<SelectedTarget> selectedTarget) {
        native::Require(compatibility_.elementId && compatibility_.formulaId,"Native aura has no package configuration");
        native::Require(std::isfinite(options.radius) && options.radius >= 1 && options.radius <= 200 &&
            options.targets >= 1 && options.targets <= 4096 && options.maxHits >= 1 && options.maxHits <= 512 &&
            options.keepPercent >= 1 && options.keepPercent <= 10000 &&
            options.speciesKeepPercent >= 1 && options.speciesKeepPercent <= 10000,
            "Native aura options are invalid");
        Runtime r(api,&cache_);
        Drain(r);
        Result result;
        auto* me = r.Invoke(r.Method(kManager,"get_ControllingHeroEntity",kHandle,{},true));
        if (!Data(r,me)) me = r.Invoke(r.Method(kManager,"get_MainPlayer",kHandle,{},true));
        auto* self = Data(r,me);
        if (!self) return result;
        BindEnums(r);
        const auto selfIdentity = Identify(r,self);
        if (selfIdentity.id <= 0 || !Alive(r,self,selfIdentity.id)) return result;
        const auto origin = Position(r,self);
        const double radius2 = static_cast<double>(options.radius)*options.radius;
        const auto now = r.Value<float>(r.Invoke(r.Method("UnityEngine.Time","get_realtimeSinceStartup","System.Single",{},true)));
        native::Require(std::isfinite(now),"Game time is invalid");
        std::erase_if(recent_,[&](const auto& item){return now < item.second || now-item.second > 30;});

        const auto kit = Prepare(r);
        if (!kit) return result;
        if (!options.keepHp && !options.holdLocks) Unlock(r);
        else std::erase_if(locks_,[&](const auto& item){
            auto* data=Data(r,Lookup(r,item.first.id));
            return !data || Identify(r,data)!=item.first;
        });

        std::vector<Object*> handles;
        if(selectedTarget)handles.push_back(Lookup(r,selectedTarget->id));
        else handles=r.Items(r.Invoke(r.Method(kManager,"GetAllMonsters",
            "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>",{},true)));
        std::set<std::int32_t> seen;
        std::vector<Candidate> candidates;
        for (auto* handle:handles) {
            try {
                auto* data = Data(r,handle);
                if (!data || !Target(r,data,options)) continue;
                const auto identity = Identify(r,data);
                if(selectedTarget&&(identity.id!=selectedTarget->id||identity.uuid!=selectedTarget->uuid))continue;
                if (identity.id<=0 || identity.id==selfIdentity.id || !seen.insert(identity.id).second || !Alive(r,data,identity.id)) continue;
                if (!AllowedRarity(r,data,options)) { ++result.shinySkipped; continue; }
                const auto point = Position(r,data);
                const double dx=origin.x-point.x,dy=origin.y-point.y,dz=origin.z-point.z;
                const auto squared=dx*dx+dy*dy+dz*dz;
                const bool species = options.rareOnly && Species(r,data);
                if (options.rareOnly) {
                    if (!Special(r,data) && !species) continue;
                    ++result.rareFound;
                    const auto name=Label(r,data);
                    if (species) result.protectedNames.push_back(name);
                    result.sightings.push_back({identity.id,point.x,point.y,point.z,
                        static_cast<float>(std::sqrt(squared)),species,name});
                }
                // Protected species are tracked across the whole map; the radius
                // only limits ordinary variants and the kill pass.
                if (!selectedTarget&&!options.scanAll&&!species&&squared>radius2) continue;
                const auto health=Hp(r,data);
                if (health.hp<=0 && health.total<=0 && health.index<=0) continue;
                // Already held at the kept HP: leave the slot to targets that still need hits.
                if (options.keepHp) {
                    const auto percent = species ? options.speciesKeepPercent : options.keepPercent;
                    const auto lock=locks_.find(identity);
                    if (lock!=locks_.end() && lock->second.total==MultiBar(r,data) && Left(health,lock->second.total)<=KeptHp(r,data,percent)) continue;
                }
                candidates.push_back({identity,squared});
            } catch (const std::exception& error) { FirstError(result,error.what()); }
        }
        std::stable_sort(candidates.begin(),candidates.end(),[](const Candidate& a,const Candidate& b){return a.squared<b.squared;});
        std::uint32_t selected{};
        for (const auto& target:candidates) {
            if (options.hitBudget!=0 && result.hits>=options.hitBudget) break;
            if (selected>=options.targets) break;
            const auto found=recent_.find(target.identity);
            if (found!=recent_.end() && now-found->second < .25) continue;
            try {
                auto* current = Lookup(r,target.identity.id);
                auto* data = Data(r,current);
                if (!Fresh(r,data,target.identity,options)) continue;
                const auto health=Hp(r,data);
                if (health.hp<=0 && health.total<=0 && health.index<=0) continue;
                if (Identify(r,self)!=selfIdentity || !Alive(r,self,selfIdentity.id)) break;
                const bool species = options.rareOnly && Species(r,data);
                ++selected;recent_[target.identity]=now;
                const auto percent = species ? options.speciesKeepPercent : options.keepPercent;
                const float floor=options.keepHp?Lock(r,data,target.identity,percent):0;
                const bool total=options.keepHp&&locks_.at(target.identity).total;
                // Keep hitting this target until it dies (kill pass) or reaches
                // the HP floor (rare pass); maxHits is only a per-target safety cap.
                Hit(r,me,self,current,kit->damageType,kit->config,kit->source,kit->collision,kit->formula,0);
                ++result.hits;
                for (std::uint32_t hit=2;hit<=options.maxHits;++hit) {
                    if (options.hitBudget!=0 && result.hits>=options.hitBudget) break;
                    auto* next = Lookup(r,target.identity.id);
                    auto* nextData = Data(r,next);
                    if (!Fresh(r,nextData,target.identity,options) || Left(Hp(r,nextData),total)<=floor ||
                        Identify(r,self)!=selfIdentity || !Alive(r,self,selfIdentity.id)) break;
                    Hit(r,me,self,next,kit->damageType,kit->config,kit->source,kit->collision,kit->formula,hit);
                    ++result.hits;
                }
                auto* afterHandle = Lookup(r,target.identity.id);
                auto* after = Data(r,afterHandle);
                if (!after || (Identify(r,after)==target.identity && !Alive(r,after,target.identity.id))) {
                    if (species) ++result.rareLost; else ++result.kills;
                    continue;
                }
                if (options.rareOnly && Left(Hp(r,after),total) <= KeptHp(r,after,percent)) ++result.weakened;
            } catch (const std::exception& error) { FirstError(result,error.what()); }
        }
        return result;
    }
    static void FirstError(Result& result,std::string_view error) { if(result.error.empty())result.error=error; }
    static Class* ClassOf(Runtime& r,Object* object) { return r.Api().v1.il2cpp_object_get_class(object); }
    static std::string Name(Runtime& r,Object* object) {
        return object?r.View().TypeName(r.Api().v1.il2cpp_class_get_type(ClassOf(r,object))):std::string{};
    }
    static Object* Property(Runtime& r,Object* object,const char* name,const char* type) {
        const auto getter=std::string("get_")+name;
        return r.Invoke(r.Method(ClassOf(r,object),getter,type),object);
    }
    template<class T> static T Get(Runtime& r,Object* object,const char* name,const char* type) {
        return r.Value<T>(Property(r,object,name,type),type);
    }
    static Object* ReadReference(Runtime& r,Object* object,const char* field,const char* type) {
        return r.Ref(object,field,type);
    }
    template<class T> static T Read(Runtime& r,Object* object,const char* name,const char* type) {
        return r.Read<T>(object,name,type);
    }
    template<class T> static void Write(Runtime& r,Object* object,const char* name,const char* type,T value) {
        r.Set<T>(object,name,type,value);
    }
    static Object* FieldBox(Runtime& r,Object* owner,const char* name,const char* type) {
        return r.FieldBox(owner,name,type);
    }
    static Object* StaticBox(Runtime& r,const char* owner,const char* name,const char* type,bool zeroWhenAbsent=false) {
        if (auto* field=r.TryField(owner,name,type,true)) return r.FieldBox(nullptr,field);
        native::Require(zeroWhenAbsent,"Aura default structure field is unavailable");
        return r.New(type,false);
    }
    static const Method* OptionalGetter(Runtime& r,Object* object,const char* name,std::string& type) {
        const auto getter=std::string("get_")+name;
        const auto* candidate=r.TryMethod(ClassOf(r,object),getter,"@value");
        if(!candidate)candidate=r.TryMethod(ClassOf(r,object),getter,"@ref");
        if(!candidate)return nullptr;
        type=r.View().TypeName(r.Api().v1.il2cpp_method_get_return_type(candidate));
        return r.Method(ClassOf(r,object),getter,type);
    }
    static std::int32_t OptionalInt(Runtime& r,Object* object,const char* name) {
        std::string type;const auto* method=OptionalGetter(r,object,name,type);if(!method)return 0;
        native::Require(type=="System.Int32"||type=="Lens.Gameplay.Modules.BigWorld.EMonsterSpecialType","Aura rarity integer shape mismatch");
        return r.Value<std::int32_t>(r.Invoke(method,object),type);
    }
    void BindEnums(Runtime& r) {
        if (enumsReady_) return;
        std::size_t index{};
        for (const char* name:{"Monster","KiBoMonster","KiBoBoss"}) kinds_[index++]=r.Enum("Lens.Gameplay.Modules.BigWorld.EEntityType",name);
        index=0;for (const char* name:{"Monster","Monster2"}) camps_[index++]=r.Enum("Lens.Gameplay.Modules.BigWorld.ECampType",name);
        alive_=r.Enum("Lens.Gameplay.Modules.BigWorld.EEntityAliveState","Alive");
        index=0;for (const char* name:{"Color","Flash","FlashAndColor","Colorful","FlashAndColorful"}) rare_[index++]=r.Enum("Lens.Gameplay.Modules.BigWorld.EMonsterSpecialType",name);
        enumsReady_=true;
    }
    bool Special(Runtime& r,Object* data) {
        bool flash{};std::string type;
        if(const auto* method=OptionalGetter(r,data,"IsFlash",type)) {
            native::Require(type=="System.Boolean","Aura shiny flag shape mismatch");flash=r.Value<bool>(r.Invoke(method,data));
        }
        const auto colorful=OptionalInt(r,data,"ColorfulId"),special=OptionalInt(r,data,"SpecialParam"),kind=OptionalInt(r,data,"SpecialTypeParam");
        (void)special;
        flash=flash||kind==rare_[1]||kind==rare_[2]||kind==rare_[4];
        const bool colored=colorful>0||kind==rare_[0]||kind==rare_[2]||kind==rare_[3]||kind==rare_[4];
        return flash||colored;
    }
    bool AllowedRarity(Runtime& r,Object* data,const Options& options) {
        bool flash{};std::string type;
        if(const auto* method=OptionalGetter(r,data,"IsFlash",type)) {
            native::Require(type=="System.Boolean","Aura shiny flag shape mismatch");flash=r.Value<bool>(r.Invoke(method,data));
        }
        const auto colorful=OptionalInt(r,data,"ColorfulId"),special=OptionalInt(r,data,"SpecialParam"),kind=OptionalInt(r,data,"SpecialTypeParam");
        (void)special;
        flash=flash||kind==rare_[1]||kind==rare_[2]||kind==rare_[4];
        const bool colored=colorful>0||kind==rare_[0]||kind==rare_[2]||kind==rare_[3]||kind==rare_[4];
        if (!flash&&!colored&&!options.includeColorful&&compatibility_.rarePetRarity&&Rare(r,data)) return false;
        return (!flash||options.includeShiny)&&(!colored||options.includeColorful);
    }
    bool Target(Runtime& r,Object* data,const Options& options) {
        const auto kind=Get<std::int32_t>(r,data,"entityType","Lens.Gameplay.Modules.BigWorld.EEntityType");
        const auto camp=Get<std::int32_t>(r,data,"campType","Lens.Gameplay.Modules.BigWorld.ECampType");
        const bool monster=std::find(kinds_.begin(),kinds_.end(),kind)!=kinds_.end();
        const bool boss=kind==kinds_[2];
        const bool hostile=std::find(camps_.begin(),camps_.end(),camp)!=camps_.end();
        return monster&&(!boss||options.includeBoss)&&hostile&&(!options.avoidMimics||!Mimic(r,data));
    }
    static Object* Data(Runtime& r,Object* handle) {
        if(!handle||!r.Value<bool>(r.Invoke(r.Method(ClassOf(r,handle),"IsValid","System.Boolean"),handle)))return nullptr;
        auto* entity=r.Invoke(r.Method(ClassOf(r,handle),"get_entity","Lens.Gameplay.Modules.BigWorld.Entity"),handle);
        auto* data=entity?ReadReference(r,entity,"data","@ref"):nullptr;
        native::Require(!data||r.Is(data,r.Class(kData)),"Aura entity data type mismatch");
        return data;
    }
    static Object* Lookup(Runtime& r,std::int32_t id) {return r.Invoke(r.Method(kManager,"GetEntity",kHandle,{"System.Int32"},true),nullptr,{&id});}
    static Identity Identify(Runtime& r,Object* data) {
        return {Get<std::int32_t>(r,data,"entityId","System.Int32"),Get<std::int32_t>(r,data,"version","System.Int32"),
            Get<std::uint32_t>(r,data,"objIndex","System.UInt32"),Read<std::uint64_t>(r,data,"UUID","System.UInt64")};
    }
    bool Alive(Runtime& r,Object* data,std::int32_t id) {
        return Get<std::int32_t>(r,data,"aliveState","Lens.Gameplay.Modules.BigWorld.EEntityAliveState")==alive_ &&
            !r.Value<bool>(r.Invoke(r.Method(kManager,"IsEntityDead","System.Boolean",{"System.Int32"},true),nullptr,{&id}));
    }
    static Vec3 Position(Runtime& r,Object* data) {
        auto* box = r.Invoke(r.Method(ClassOf(r,data),"GetPosition","UnityEngine.Vector3"),data);
        Vec3 point{Read<float>(r,box,"x","System.Single"),Read<float>(r,box,"y","System.Single"),Read<float>(r,box,"z","System.Single")};
        native::Require(std::isfinite(point.x)&&std::isfinite(point.y)&&std::isfinite(point.z),"Aura position is invalid");return point;
    }
    static float FloatProperty(Runtime& r,Object* owner,const char* name) {
        std::string type;const auto* method=OptionalGetter(r,owner,name,type);native::Require(method!=nullptr,"Aura health property is unavailable");
        auto* boxed = r.Invoke(method,owner);
        float value{};
        if(type=="System.Single")value=r.Value<float>(boxed);
        else {
            native::Require(type=="Lens.Gameplay.Modules.BigWorld.MyFloat","Aura health value type mismatch");
            value=r.Value<float>(r.Invoke(r.Method("Lens.Gameplay.Utility.MyFloatUtility","GetFloat","System.Single",{type},true),nullptr,{r.Payload(boxed)}));
        }
        native::Require(std::isfinite(value),"Aura health value is invalid");return value;
    }
    static Health Hp(Runtime& r,Object* data) {
        auto* property = Property(r,data,"aliveProperty","Lens.Gameplay.Modules.BigWorld.AliveProperty");
        native::Require(property!=nullptr,"Aura alive property is unavailable");
        return {FloatProperty(r,property,"hp"),FloatProperty(r,property,"TotalHp"),Get<std::int32_t>(r,property,"hpIndex","System.Int32")};
    }
    bool Fresh(Runtime& r,Object* data,const Identity& identity,const Options& options) {
        return data&&Identify(r,data)==identity&&Target(r,data,options)&&Alive(r,data,identity.id)&&AllowedRarity(r,data,options);
    }
    bool Mimic(Runtime& r,Object* data);
    float Hit(Runtime& r,Object* me,Object* self,Object* target,Object* damageType,Object* config,Object* source,Object* collision,Object* formula,std::uint32_t offset);
    void Drain(Runtime& r);
    Compatibility compatibility_;
    native::Cache cache_;
    std::array<std::int32_t,3> kinds_{};
    std::array<std::int32_t,2> camps_{};
    std::array<std::int32_t,5> rare_{};
    std::int32_t alive_{};
    bool enumsReady_{};
    std::map<Identity,double> recent_;
    std::map<Identity,HpLock> locks_;
    std::map<std::int32_t,bool> rareByConfig_;
    std::map<std::int32_t,std::int32_t> petByConfig_;
    std::set<std::uint32_t> protectedPets_;
    std::vector<PendingReturn> pendingReturns_;
};

inline bool Aura::Mimic(Runtime& r,Object* data) {
    if (compatibility_.blockedConfigId && Get<std::int32_t>(r,data,"configId","System.Int32")==static_cast<std::int32_t>(compatibility_.blockedConfigId)) return true;
    if (compatibility_.blockedPetId) {
        std::string type;
        if (const auto* get=OptionalGetter(r,data,"config",type)) {
            auto* config = r.Invoke(get,data);
            if (config) {
                if (const auto* pet=r.TryMethod(ClassOf(r,config),"get_petId","System.Int32")) {
                    if (r.Value<std::int32_t>(r.Invoke(pet,config))==static_cast<std::int32_t>(compatibility_.blockedPetId)) return true;
                }
            }
        }
    }
    const auto name=r.View().ReadString(Property(r,data,"configName","System.String")).value_or(std::string{});
    // Exact game-data name identifiers, not UI copy: Japanese and Chinese mimic names.
    return name.find("\xE3\x83\x9F\xE3\x83\x9F\xE3\x83\x83\xE3\x82\xAF")!=std::string::npos ||
        name.find("\xE5\xAE\x9D\xE7\xAE\xB1\xE6\x80\xAA")!=std::string::npos;
}
inline float Aura::Hit(Runtime& r,Object* me,Object* self,Object* target,Object* damageType,Object* config,
                      Object* source,Object* collision,Object* formula,std::uint32_t offset) {
    const auto* release=r.Method("Lens.Framework.ClassManager","Free","System.Void",{"Lens.Framework.IClass"},true);
    auto* element = r.Invoke(r.Method("Lens.Framework.ClassManager","Get","Lens.Framework.IClass",{"System.Type"},true),nullptr,{damageType});
    native::Require(element!=nullptr,"Damage element pool returned null");
    bool handedOff{};
    std::int32_t version{};std::uint32_t index{};bool identified{};
    try {
        native::Require(r.Is(element,r.Class(kElement)),"Damage element pool returned an incompatible object");
        version=Get<std::int32_t>(r,element,"version","System.Int32");index=Get<std::uint32_t>(r,element,"objIndex","System.UInt32");identified=true;
        bool no{};
        std::uint64_t zero64{};
        std::int32_t one=1;
        r.Invoke(r.Method(ClassOf(r,element),"set_isRemote","System.Void",{"System.Boolean"}),element,{&no});
        r.Invoke(r.Method(ClassOf(r,element),"set_RemoveWhenSwitchClient","System.Void",{"System.Boolean"}),element,{&no});
        r.Invoke(r.Method(ClassOf(r,element),"set_uniqueId","System.Void",{"System.UInt64"}),element,{&zero64});
        r.Invoke(r.Method(ClassOf(r,element),"set_parentUniqueId","System.Void",{"System.UInt64"}),element,{&zero64});
        r.Invoke(r.Method(ClassOf(r,element),"SetExecutor","System.Void",{kHandle,kHandle,kHandle,kHandle}),element,{me,target,me,nullptr});
        auto* verify = r.New("CustomBattleVerifyInfo",false);
        const auto kind=r.Enum("Protocal.Cs.SkillVerifyType","SkillVerifyTypeGM");
        const auto time=r.Value<double>(r.Invoke(r.Method("Azur.Gameplay.Core.Misc.TimeUtility","get_NowMillisecond","System.Double",{},true)));
        native::Require(std::isfinite(time)&&time>=0&&time<static_cast<double>(UINT64_MAX)-64,"Aura operation time is invalid");
        const auto stamp=static_cast<std::uint64_t>(std::floor(time))+offset;
        Write<std::int32_t>(r,verify,"skillVerifyType","Protocal.Cs.SkillVerifyType",kind);
        Write<std::uint64_t>(r,verify,"opTime","System.UInt64",stamp);
        if(const auto* parse=r.TryMethod(ClassOf(r,element),"Parse","System.Void",
            {"Azur.Core.MMap.ConfigObject","Lens.Gameplay.Modules.BigWorld.SkillSourceStruct","CustomBattleVerifyInfo"})) {
            r.Invoke(parse,element,{r.Payload(config),r.Payload(source),r.Payload(verify)});
        } else {
            std::int32_t zero{};
            r.Invoke(r.Method(ClassOf(r,element),"Parse","System.Void",
                {"Azur.Core.MMap.ConfigObject","System.Int32","System.UInt64","CustomBattleVerifyInfo"}),
                element,{r.Payload(config),&zero,&zero64,r.Payload(verify)});
        }
        r.Invoke(r.Method(ClassOf(r,element),"set_numberLayers","System.Void",{"System.Int32"}),element,{&one});
        r.Invoke(r.Method(ClassOf(r,element),"SetCurrentCollisionInfo","System.Void",{"Lens.Gameplay.Modules.BigWorld.CollisionInfo"}),element,{r.Payload(collision)});
        auto* parameters = Property(r,element,"functionParams","System.Collections.Generic.List<System.Int32>");
        float estimate{};
        if(formula && parameters && Get<std::int32_t>(r,parameters,"Count","System.Int32")>0) {
            auto* targetData = Data(r,target);
            const auto value=r.Value<float>(r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.FormulaUtility","Calculate","System.Single",
                {"Lens.Gameplay.Modules.BigWorld.Config.TElement_formula","Lens.Gameplay.Modules.BigWorld.IElement","System.Collections.Generic.List<System.Int32>",kAlive,kAlive,kAlive},true),
                nullptr,{formula,element,parameters,self,targetData,self}));
            if(std::isfinite(value)&&value>0)estimate=value;
        }
        auto* entity=r.Invoke(r.Method(ClassOf(r,target),"get_entity","Lens.Gameplay.Modules.BigWorld.Entity"),target);
        native::Require(entity!=nullptr,"Aura target entity disappeared");
        const auto* execute=r.Method(ClassOf(r,entity),"Execute","System.Void",{"Lens.Gameplay.Modules.BigWorld.IElement"});
        handedOff=true;
        r.Invoke(execute,entity,{element});
        return estimate;
    } catch (...) {
        if(!handedOff) {
            try { r.Invoke(release,nullptr,{element}); }
            catch (...) {
                native::Require(identified,"Incompatible aura pool object cannot be retained for retry");
                const auto handle=r.Api().v1.il2cpp_gchandle_new(element,false);
                native::Require(handle!=nullptr,"Failed aura pool return could not be retained");
                try { pendingReturns_.push_back({handle,version,index}); }
                catch (...) { r.Api().v1.il2cpp_gchandle_free(handle);throw; }
                throw;
            }
        }
        throw;
    }
}
inline void Aura::Drain(Runtime& r) {
    if(pendingReturns_.empty())return;
    const auto* release=r.Method("Lens.Framework.ClassManager","Free","System.Void",{"Lens.Framework.IClass"},true);
    for(auto it=pendingReturns_.begin();it!=pendingReturns_.end();) {
        auto* element=r.Api().v1.il2cpp_gchandle_get_target(it->handle);
        native::Require(element!=nullptr,"Retained aura pool object is unavailable");
        // Free may throw after changing the pool state. A returned or recycled
        // object no longer belongs to this request and must not be freed twice.
        if(Get<std::int32_t>(r,element,"version","System.Int32")==it->version&&
           Get<std::uint32_t>(r,element,"objIndex","System.UInt32")==it->index&&
           !Get<bool>(r,element,"free","System.Boolean"))r.Invoke(release,nullptr,{element});
        r.Api().v1.il2cpp_gchandle_free(it->handle);it=pendingReturns_.erase(it);
    }
}
} // namespace cabbird::plugins::native_aura
