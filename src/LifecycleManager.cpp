#include "LifecycleManager.h"
#include "RefIndex.h"

#include <deki/Scene.h>
#include <deki/Object.h>
#include <deki/Engine.h>
#include <deki/SceneSystem.h>
#include <deki/reflection/Property.h>
#include <deki/reflection/ObjectRef.h>
#include <deki/reflection/ComponentRegistry.h>
#include <deki/assets/AssetRef.h>
#include <deki/assets/AssetManager.h>
#include <deki/LogSystem.h>
#include <deki/profiling/Profiler.h>

#include <algorithm>
#include <unordered_set>
#include <cstdio>
#include <vector>

// Helper to collect the components of Persistent objects

namespace Deki
{

static void CollectPersistentComponents(std::vector<Component*>& components)
{
    const auto& persistentObjects = Engine::GetInstance().GetSceneSystem().GetPersistentObjects();
    for (Object* obj : persistentObjects)
    {
        for (Component* comp : obj->GetComponents())
        {
            components.push_back(comp);
        }
    }
}

namespace
{
// Borrows a reusable scratch vector, or uses its own storage when that buffer
// is already in use further up the stack. Either way the snapshot is the
// same; this only decides where the copy lives.
class ScratchSnapshot
{
public:
    ScratchSnapshot(std::vector<Component*>& shared, bool& inUse)
        : m_InUse(inUse),
          m_Owned(!inUse)
    {
        if (m_Owned)
        {
            inUse = true;
            m_Target = &shared;
            m_Target->clear();
        }
        else
        {
            m_Target = &m_Fallback;
        }
    }
    ~ScratchSnapshot()
    {
        if (m_Owned)
        {
            m_InUse = false;
        }
    }

    std::vector<Component*>& Get() { return *m_Target; }

private:
    bool& m_InUse;
    bool m_Owned;
    std::vector<Component*>* m_Target;
    std::vector<Component*> m_Fallback;
};
}  // namespace

// Static profiling callbacks - null by default (no profiling on embedded devices)
LifecycleProfileBeginCallback LifecycleManager::s_ProfileBegin = nullptr;
LifecycleProfileEndCallback LifecycleManager::s_ProfileEnd = nullptr;

void LifecycleManager::SetProfilingCallbacks(LifecycleProfileBeginCallback begin, LifecycleProfileEndCallback end)
{
    s_ProfileBegin = begin;
    s_ProfileEnd = end;
}

// Helper to get profile name for a component method
static void GetProfileName(char* buffer, size_t size, Component* component, const char* methodName)
{
    const ComponentMeta* meta = ComponentRegistry::Instance().GetMeta(component->GetType());
    if (meta && meta->name)
    {
        snprintf(buffer, size, "%s.%s", meta->name, methodName);
    }
    else
    {
        snprintf(buffer, size, "Unknown.%s", methodName);
    }
}

bool LifecycleManager::DeferDestroy(Object* object)
{
    if (m_DeferDepth == 0)
    {
        return false;
    }
    m_DestroyedObjects.push_back(object);
    return true;
}

bool LifecycleManager::DeferRemoval(Component* component)
{
    if (m_DeferDepth == 0)
    {
        return false;
    }
    component->MarkRemoved();
    m_RemovedComponents.push_back(component);
    return true;
}

void LifecycleManager::ForgetDeferred(const Object* object)
{
    m_DestroyedObjects.erase(std::remove(m_DestroyedObjects.begin(), m_DestroyedObjects.end(), object),
                             m_DestroyedObjects.end());
}

void LifecycleManager::ForgetDeferred(const Component* component)
{
    m_RemovedComponents.erase(std::remove(m_RemovedComponents.begin(), m_RemovedComponents.end(), component),
                              m_RemovedComponents.end());
}

void LifecycleManager::EndDeferring()
{
    // Still deferring while these run: a destructor that destroys something
    // adds to the lists instead of freeing under this loop.
    if (m_DeferDepth == 1)
    {
        while (!m_RemovedComponents.empty() || !m_DestroyedObjects.empty())
        {
            if (!m_RemovedComponents.empty())
            {
                Component* component = m_RemovedComponents.back();
                m_RemovedComponents.pop_back();
                component->GetOwner()->RemoveComponentNow(component);
            }
            else
            {
                Object* object = m_DestroyedObjects.back();
                m_DestroyedObjects.pop_back();
                object->m_Flags &= static_cast<uint8_t>(~Object::kFlagPendingDestroy);
                Scene::FinishDestroy(object->GetOwnerScene(), object);
            }
        }
    }
    --m_DeferDepth;
}

void LifecycleManager::ProcessInternalAwake(Scene* scene)
{
    DEKI_PROFILE_SCOPE_C("lifecycle", "ProcessInternalAwake");
    if (!scene)
    {
        return;
    }
    DeferredDestroys deferred(*this);

    char profileName[128];

    // Resolve AssetRefs and ObjectRefs for components that have not resolved
    // yet, BEFORE any user code (Awake/Start) runs. m_RefsResolved stops this
    // repeating every frame in edit mode, where HasAwoken is never set.
    // Iterate a snapshot: GetActiveComponents() is the live cache, rebuilt
    // lazily, and user code below can create or destroy objects that rebuild
    // it mid-iteration. New components are handled on a later pass.
    const RefIndex index(scene);
    ScratchSnapshot scratch(m_SnapshotScratch, m_SnapshotScratchInUse);
    std::vector<Component*>& snapshot = scratch.Get();
    snapshot.assign(scene->GetActiveComponents().begin(), scene->GetActiveComponents().end());
    for (auto* component : snapshot)
    {
        Object* owner = component->GetOwner();
        if (owner && !component->IsRemoved() && owner->IsActiveInHierarchy() && !component->HasAwoken() &&
            !component->HasRefsResolved())
        {
            // Profile with component name: "TestComponent.InternalAwake"
            if (s_ProfileBegin)
            {
                GetProfileName(profileName, sizeof(profileName), component, "InternalAwake");
                s_ProfileBegin(profileName);
            }

            LogSystem::SetLogContext(owner->GetId());
            ResolveAssetRefs(component);
            ResolveObjectRefs(component, scene);
            LogSystem::ClearLogContext();
            component->MarkRefsResolved();

            if (s_ProfileEnd)
            {
                s_ProfileEnd();
            }
        }
    }
}

void LifecycleManager::ProcessAwake(Scene* scene)
{
    DEKI_PROFILE_SCOPE_C("lifecycle", "ProcessAwake");
    if (!scene)
    {
        return;
    }
    DeferredDestroys deferred(*this);

    char profileName[128];

    // Snapshot (see ProcessInternalAwake): Awake() may instantiate/destroy objects and
    // rebuild the live components cache, which would invalidate a range-for over it.
    ScratchSnapshot scratch(m_SnapshotScratch, m_SnapshotScratchInUse);
    std::vector<Component*>& snapshot = scratch.Get();
    snapshot.assign(scene->GetActiveComponents().begin(), scene->GetActiveComponents().end());
    for (auto* component : snapshot)
    {
        Object* owner = component->GetOwner();
        if (owner && !component->IsRemoved() && owner->IsActiveInHierarchy() && !component->HasAwoken())
        {
            // Profile with component name: "TestComponent.Awake"
            if (s_ProfileBegin)
            {
                GetProfileName(profileName, sizeof(profileName), component, "Awake");
                s_ProfileBegin(profileName);
            }

            LogSystem::SetLogContext(owner->GetId());
            component->Awake();
            LogSystem::ClearLogContext();
            component->MarkAwoken();

            if (s_ProfileEnd)
            {
                s_ProfileEnd();
            }
        }
    }
}

void LifecycleManager::ProcessStart(Scene* scene)
{
    DEKI_PROFILE_SCOPE_C("lifecycle", "ProcessStart");
    if (!scene)
    {
        return;
    }
    DeferredDestroys deferred(*this);

    char profileName[128];

    // Snapshot (see ProcessInternalAwake): Start() may instantiate/destroy objects and
    // rebuild the live components cache, which would invalidate a range-for over it.
    ScratchSnapshot scratch(m_SnapshotScratch, m_SnapshotScratchInUse);
    std::vector<Component*>& snapshot = scratch.Get();
    snapshot.assign(scene->GetActiveComponents().begin(), scene->GetActiveComponents().end());
    for (auto* component : snapshot)
    {
        Object* owner = component->GetOwner();
        if (owner && !component->IsRemoved() && owner->IsActiveInHierarchy() && !component->HasStarted())
        {
            // Profile with component name: "TestComponent.Start"
            if (s_ProfileBegin)
            {
                GetProfileName(profileName, sizeof(profileName), component, "Start");
                s_ProfileBegin(profileName);
            }

            LogSystem::SetLogContext(owner->GetId());
            component->Start();
            LogSystem::ClearLogContext();
            component->MarkStarted();

            if (s_ProfileEnd)
            {
                s_ProfileEnd();
            }
        }
    }
}

void LifecycleManager::ProcessUpdate(Scene* scene)
{
    DEKI_PROFILE_SCOPE_C("lifecycle", "ProcessUpdate");
    if (!scene)
    {
        return;
    }
    DeferredDestroys deferred(*this);

    char profileName[128];

    // Collect all components: scene + Persistent objects
    ScratchSnapshot scratch(m_UpdateScratch, m_UpdateScratchInUse);
    std::vector<Component*>& allComponents = scratch.Get();
    const auto& live = scene->GetActiveComponents();
    // assign() rather than a push_back loop, which would reallocate as it
    // grows.
    allComponents.assign(live.begin(), live.end());
    CollectPersistentComponents(allComponents);

    for (auto* component : allComponents)
    {
        // DeclaresUpdate() comes from the class declaration: no Update member,
        // no call. A data component is skipped here at the cost of one load.
        if (!component->DeclaresUpdate())
        {
            continue;
        }
        Object* owner = component->GetOwner();
        if (owner && !component->IsRemoved() && owner->IsActiveInHierarchy() && component->HasStarted())
        {
            // Profile with component name: "TestComponent.Update"
            if (s_ProfileBegin)
            {
                GetProfileName(profileName, sizeof(profileName), component, "Update");
                s_ProfileBegin(profileName);
            }

            LogSystem::SetLogContext(owner->GetId());
            component->Update();
            LogSystem::ClearLogContext();

            if (s_ProfileEnd)
            {
                s_ProfileEnd();
            }
        }
    }
}

LifecycleManager* LifecycleManager::s_Updating = nullptr;

void LifecycleManager::ForgetUpdate(const Component* component)
{
    std::replace(m_RuntimeUpdates.begin(), m_RuntimeUpdates.end(), const_cast<Component*>(component),
                 static_cast<Component*>(nullptr));
}

void LifecycleManager::ForgetUpdates(const Object& object)
{
    for (const Component* component : object.GetComponents())
    {
        ForgetUpdate(component);
    }
}

// The tree's order is the editor's (updateComponentsRecursive in
// PlayMode.cpp), so the standalone runtime ticks component physics
// identically to play-in-editor.
void LifecycleManager::ListRuntimeUpdates(const Object* object)
{
    if (!object)
    {
        return;
    }
    for (Component* component : object->GetComponents())
    {
        if (component->NeedsRuntimeUpdate())
        {
            m_RuntimeUpdates.push_back(component);
        }
    }
    for (const Object* child : object->GetChildren())
    {
        ListRuntimeUpdates(child);
    }
}

namespace
{
// Being destroyed itself, or with something it hangs under.
bool IsGoing(const Object* object)
{
    while (object && !object->IsPendingDestroy())
    {
        object = object->GetParent();
    }
    return object != nullptr;
}
}  // namespace

void LifecycleManager::ProcessRuntimeUpdate(Scene* scene, float deltaTime)
{
    DEKI_PROFILE_SCOPE_C("lifecycle", "ProcessRuntimeUpdate");
    if (!scene)
    {
        return;
    }
    DeferredDestroys deferred(*this);

    if (m_RuntimeUpdatesOf != scene || m_RuntimeUpdatesStamp != Object::s_StructureStamp)
    {
        m_RuntimeUpdates.clear();
        for (const Object* object : scene->GetObjects())
        {
            ListRuntimeUpdates(object);
        }
        m_RuntimeUpdatesOf = scene;
        m_RuntimeUpdatesStamp = Object::s_StructureStamp;
    }

    // By index: one that adds objects does not change the list under this
    // loop, but one that updates a scene again may.
    LifecycleManager* const before = s_Updating;
    s_Updating = this;
    for (size_t i = 0; i < m_RuntimeUpdates.size(); ++i)
    {
        Component* component = m_RuntimeUpdates[i];
        if (!component || component->IsRemoved() ||
            (!m_DestroyedObjects.empty() && IsGoing(component->GetOwner())))
        {
            continue;
        }
        if (s_ProfileBegin)
        {
            const ComponentMeta* meta = ComponentRegistry::Instance().GetMeta(component->GetType());
            s_ProfileBegin(meta && meta->name ? meta->name : "Unknown");
        }
        component->RuntimeUpdate(deltaTime);
        if (s_ProfileEnd)
        {
            s_ProfileEnd();
        }
    }
    s_Updating = before;
}

void LifecycleManager::ResolveObjectRefs(Component* component, Scene* scene)
{
    // Zero-overhead: call generated virtual method that does direct field access
    component->ResolveObjectRefs(scene);
}

void LifecycleManager::ResolveAssetRefs(Component* component)
{
    // Fast path: skip types known to have no metadata (avoids repeated hash lookups)
    static std::unordered_set<uint32_t> s_NoMetaTypes;

    uint32_t typeId = component->GetType();
    if (s_NoMetaTypes.count(typeId))
    {
        return;
    }

    const ComponentMeta* meta = ComponentRegistry::Instance().GetMeta(typeId);
    if (!meta || !meta->properties)
    {
        s_NoMetaTypes.insert(typeId);
        return;
    }

    auto* assetMgr = Deki::AssetManager::Get();
    if (!assetMgr)
    {
        return;
    }

    // Iterate through properties looking for AssetRef types
    for (int i = 0; i < meta->propertyCount; ++i)
    {
        const PropertyInfo& prop = meta->properties[i];
        if (prop.type != PropertyType::AssetRef)
        {
            continue;
        }
        if (!prop.assetType)
        {
            continue;
        }

        // Skip non-cacheable asset types (e.g., Scene) during eager resolution.
        // These are loaded on-demand when the component calls AssetRef::Get().
        if (!assetMgr->IsTypeCacheable(prop.assetType))
        {
            continue;
        }

        // Get the AssetRefBase at the property offset
        Deki::AssetRefBase* ref =
            reinterpret_cast<Deki::AssetRefBase*>(reinterpret_cast<char*>(component) + prop.offset);

        // Skip if already loaded, no GUID, or already attempted
        if (ref->ptr || ref->guid.empty() || ref->loadAttempted)
        {
            continue;
        }

        ref->loadAttempted = true;

        DEKI_LOG_INTERNAL("ResolveAssetRefs: Loading '%s' GUID=%s type=%s", prop.name, ref->guid.c_str(),
                          prop.assetType);

        // Load the asset using unified AssetManager
        ref->ptr = assetMgr->LoadByGuidAndType(ref->guid, prop.assetType);

        // Notify component of resolved asset (for SubAsset frame lookup, etc.)
        if (ref->ptr)
        {
            // For sub-assets, source holds the frame GUID needed for FindFrame()
            const char* resolveGuid = ref->source.empty() ? ref->guid.c_str() : ref->source.c_str();
            component->OnAssetRefResolved(prop.name, ref->ptr, resolveGuid);
        }
        else
        {
            // AssetRef::Get() tries again later. A file that is not there yet
            // is a normal state, as in LoadByGuidAndType, which warns itself
            // when a file is there and does not load: the editor bakes a text's
            // font size after its scene opens, so on a fresh cache every text
            // misses once here.
            ref->loadAttempted = false;
            DEKI_LOG_INTERNAL("AssetRef '%s' not loaded yet: GUID=%s, type=%s", prop.name, ref->guid.c_str(),
                              prop.assetType);
        }
    }
}

}  // namespace Deki
