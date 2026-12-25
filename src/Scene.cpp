#include <deki/Scene.h>
#include <deki/ThreadLocal.h>
#include "AuthoredFormat.h"

#include <algorithm>
#include <memory>
#include <new>
#include <functional>
#include <typeinfo>
#include <cstring>
#include <unordered_map>

#include <deki/Object.h>
#include <deki/Engine.h>
#include <deki/SceneSystem.h>
#include "LifecycleManager.h"
#include <deki/LogSystem.h>
#include <deki/providers/FileSystem.h>
#include <deki/providers/IFileSystem.h>
#include <deki/SceneMessagePack.h>
#include "MissingComponent.h"
#include "ObjectInternal.h"
#include "RefIndex.h"
#include "reflection/FormerTypeIds.h"
#include <deki/Time.h>
#include <deki/assets/AssetManager.h>
#include <deki/SceneMigration.h>
#include <deki/ScreenAnchor.h>

#ifdef DEKI_EDITOR
#include <fstream>
#include <filesystem>
#include <set>
#include <system_error>
#include <unordered_set>
#include <nlohmann/json.hpp>
#include <deki/reflection/ComponentRegistry.h>
#include <deki/reflection/Property.h>
#include <deki/reflection/ObjectRef.h>
#include <deki/assets/AssetRef.h>
#include <deki/Color.h>
#include <deki/Vector.h>
#endif

namespace Deki
{

#ifdef DEKI_EDITOR

namespace
{
// Write `content` to `path` without ever leaving the destination truncated.
//
// A scene is the user's source asset - the only copy of their work. Streaming
// straight into it opens a window where a crash, a kill, or a full disk leaves
// a zero-byte or half-written file with the original already gone. Writing to a
// sibling temp file and renaming it over the destination closes that window:
// either the old content survives intact or the new content lands whole.
//
// The stream is also flushed and checked *before* the rename. std::ofstream
// buffers, so testing good() while the buffer is still pending reports success
// for a write that never reached the disk - which would let the editor clear
// its dirty flag over a file it failed to save.
bool AtomicWriteTextFile(const std::string& path, const std::string& content)
{
    namespace fs = std::filesystem;

    fs::path target(path);
    fs::path tmp = target;
    tmp += ".tmp";

    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        if (!file.is_open())
        {
            DEKI_LOG_ERROR("AtomicWriteTextFile: cannot open temp file '%s'", tmp.string().c_str());
            return false;
        }

        file.write(content.data(), static_cast<std::streamsize>(content.size()));
        file.flush();

        if (!file.good())
        {
            DEKI_LOG_ERROR("AtomicWriteTextFile: write failed for '%s' (disk full or read-only?)",
                           tmp.string().c_str());
            file.close();
            std::error_code rmEc;
            fs::remove(tmp, rmEc);
            return false;
        }

        file.close();
        if (file.fail())
        {
            DEKI_LOG_ERROR("AtomicWriteTextFile: close failed for '%s'", tmp.string().c_str());
            std::error_code rmEc;
            fs::remove(tmp, rmEc);
            return false;
        }
    }

    std::error_code ec;
    fs::rename(tmp, target, ec);
    if (ec)
    {
        // The temp file holds good content and the destination is untouched, so
        // leave both in place - the caller reports failure and the user's
        // previous save is still on disk.
        DEKI_LOG_ERROR("AtomicWriteTextFile: rename '%s' -> '%s' failed: %s", tmp.string().c_str(),
                       target.string().c_str(), ec.message().c_str());
        return false;
    }

    return true;
}
}  // namespace
#endif

#ifdef DEKI_EDITOR
namespace
{
// Side-table mapping a component pointer to the JSON property keys that
// were present in the scene file but unknown to the component's current
// metadata. Used to forward-carry property values across hot-reload when
// a new DLL adds a previously-unknown field.
//
// Lives outside Component so we don't change its ABI - plugin DLLs
// built against the old layout keep working.
using UnknownProps = std::unordered_map<std::string, nlohmann::json>;
std::unordered_map<const Component*, UnknownProps>& UnknownPropsTable()
{
    static std::unordered_map<const Component*, UnknownProps> s_Table;
    return s_Table;
}

// Diagnostic record of the same keys, as {component type name, key}.
//
// Deliberately NOT read back out of UnknownPropsTable: that table is keyed
// by component pointer and nothing erases a row when a component is
// destroyed, so after a scene is freed its keys are dangling. Reading them
// to report a type name is a use-after-free. This copies the name at load
// time, while the component is unquestionably alive, and holds no pointer.
std::vector<std::pair<std::string, std::string>>& UnknownPropsLog()
{
    static std::vector<std::pair<std::string, std::string>> s_Log;
    return s_Log;
}

// Keys read through a DEKI_RENAMED_FROM alias, same shape and lifetime rules.
std::vector<std::pair<std::string, std::string>>& LegacyPropsLog()
{
    static std::vector<std::pair<std::string, std::string>> s_Log;
    return s_Log;
}

std::vector<ComponentsMigration>& ComponentsMigrations()
{
    static std::vector<ComponentsMigration> s_List;
    return s_List;
}
}  // namespace

void RegisterComponentsMigration(ComponentsMigration migration)
{
    auto& list = ComponentsMigrations();
    if (migration && std::find(list.begin(), list.end(), migration) == list.end())
    {
        list.push_back(migration);
    }
}

void UnregisterComponentsMigration(ComponentsMigration migration)
{
    auto& list = ComponentsMigrations();
    list.erase(std::remove(list.begin(), list.end(), migration), list.end());
}

void RunComponentsMigrations(nlohmann::json& components)
{
    if (!components.is_array())
    {
        return;
    }
    for (ComponentsMigration m : ComponentsMigrations())
    {
        m(components);
    }
}

#endif

#ifdef DEKI_EDITOR
void Internal::ForgetComponentData(const Component* component)
{
    UnknownPropsTable().erase(component);
}

std::vector<std::pair<std::string, std::string>> Scene::CollectUnknownProperties()
{
    return UnknownPropsLog();
}

void Scene::ClearUnknownProperties()
{
    UnknownPropsLog().clear();
    LegacyPropsLog().clear();
}

std::vector<std::pair<std::string, std::string>> Scene::CollectLegacyProperties()
{
    return LegacyPropsLog();
}
#endif

// Layout tripwire - see the longer note in Object.cpp. Scene is milder than
// Object (packages hold Scene* and call out-of-line methods rather than
// reading members inline), but deki-editor.dll constructs one by value in
// AssetPipeline::CompileSceneFile, so the size must still agree across configs.
// Measured at 112 in both (120 before the kept scene bytes became a Buffer).
#if defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8
static_assert(sizeof(Scene) == 112, "sizeof(Scene) changed. Verify the editor and a runtime config "
                                    "(a game build, DEKI_EDITOR off) still agree, and bump "
                                    "kDekiReflectionAbiVersion in interop/ReflectionAbi.h.");
#endif

Scene::Scene()
    : m_NextDekiObjectId(1),
      m_IsLoaded(false)
{
}

#ifdef DEKI_EDITOR
namespace
{
// Destruction-notification callbacks, keyed by scene.
//
// Not a member, for the same reason Object's instance payload is not one:
// a std::function member would make sizeof(Scene) depend on DEKI_EDITOR.
// Same single-definition rule as UnknownPropsTable above - non-inline, one
// table per process.
//
// Only a handful of scenes are ever live and this is read once per
// DestroyDekiObject, so the lookup is nowhere near a hot path.
std::unordered_map<const Scene*, Scene::OnObjectsAboutToBeDestroyedFn>& DestroyCallbackTable()
{
    static std::unordered_map<const Scene*, Scene::OnObjectsAboutToBeDestroyedFn> s_Table;
    return s_Table;
}
}  // namespace

void Scene::SetOnObjectsAboutToBeDestroyed(OnObjectsAboutToBeDestroyedFn fn)
{
    if (fn)
    {
        DestroyCallbackTable()[this] = std::move(fn);
    }
    else
    {
        DestroyCallbackTable().erase(this);
    }
}
#endif

Scene::~Scene()
{
#ifdef DEKI_EDITOR
    // Keyed by `this`; a stale row would fire a dead callback for whatever scene
    // is allocated here next.
    DestroyCallbackTable().erase(this);
#endif
    ClearScene();
}

void Scene::ClearScene()
{
    for (auto* obj : m_Objects)
    {
        delete obj;
    }
    m_Objects.clear();
    ++Object::s_StructureStamp;
    m_ComponentsCache.clear();
    m_ComponentsCacheDirty = true;
    m_IsLoaded = false;
}

// =============================================================================
// Static loading methods
// =============================================================================

// The copy Instantiate reads: in external RAM where the board has it (a
// scene's bytes are cold, read again only to instantiate it), internal RAM
// otherwise. False when it does not fit.
bool Scene::KeepSceneData(size_t size)
{
    const Memory::Region region = Memory::IsExternalAvailable() ? Memory::External : Memory::Internal;
    return m_SceneData.Allocate(size ? size : 1, region);
}

Scene* Scene::Load(const char* path, bool cache)
{
    if (!path)
    {
        DEKI_LOG_ERROR("Scene::Load: Path is null");
        return nullptr;
    }

    auto* mgr = Deki::AssetManager::Get();
    if (!mgr)
    {
        return nullptr;
    }

    return mgr->Load<Scene>(path, cache);
}

Scene* Scene::LoadInternal(const char* path)
{
    if (!path)
    {
        DEKI_LOG_ERROR("Scene::LoadInternal: Path is null");
        return nullptr;
    }

    // Use FileSystem if available
    if (!FileSystem::IsInitialized())
    {
        DEKI_LOG_ERROR("Scene::LoadInternal: FileSystem not initialized");
        return nullptr;
    }

    IFileSystem* fs = FileSystem::GetFileSystemForPath(path);
    if (!fs)
    {
        DEKI_LOG_ERROR("Scene::LoadInternal: No filesystem available");
        return nullptr;
    }

    // Open file
    IFileSystem::FileHandle handle = fs->OpenFile(path, IFileSystem::OpenMode::ReadBinary);
    if (!handle)
    {
        DEKI_LOG_ERROR("Scene::LoadInternal: Failed to open file '%s'", path);
        return nullptr;
    }

    // Get file size
    long fileSize = fs->GetFileSize(handle);
    if (fileSize <= 0)
    {
        fs->CloseFile(handle);
        DEKI_LOG_ERROR("Scene::LoadInternal: Invalid file size for '%s'", path);
        return nullptr;
    }

    // The whole file is held for re-instantiation and read straight into
    // that copy. A scene too big for the free RAM fails to load rather than
    // resetting the board: the copy is a Buffer, which returns nothing
    // instead of aborting.
    std::unique_ptr<Scene> scene(new Scene());
    if (!scene->KeepSceneData(static_cast<size_t>(fileSize)))
    {
        fs->CloseFile(handle);
        DEKI_LOG_ERROR("Scene::LoadInternal: '%s' (%ld bytes) does not fit in the free memory", path, fileSize);
        return nullptr;
    }
    size_t bytesRead = fs->ReadFile(handle, scene->m_SceneData.Data(), static_cast<size_t>(fileSize));
    fs->CloseFile(handle);

    if (bytesRead != static_cast<size_t>(fileSize))
    {
        DEKI_LOG_ERROR("Scene::LoadInternal: Failed to read file '%s'", path);
        return nullptr;
    }

    // Parse MessagePack data (works in both editor and runtime)
    SceneFormat::SceneMsgPackParser parser(scene->m_SceneData.Data(), bytesRead);
    bool success = parser.ParseScene(scene.get());

    if (!success)
    {
        DEKI_LOG_ERROR("Scene::LoadInternal: Failed to parse scene '%s'", path);
        return nullptr;
    }

    scene->m_IsLoaded = true;

    // Extract name from path
    std::string pathStr(path);
    size_t lastSlash = pathStr.find_last_of("/\\");
    if (lastSlash != std::string::npos)
    {
        scene->m_Name = pathStr.substr(lastSlash + 1);
    }
    else
    {
        scene->m_Name = path;
    }

    return scene.release();
}

Scene* Scene::LoadFromMemory(const uint8_t* data, size_t size)
{
    if (!data || size == 0)
    {
        DEKI_LOG_ERROR("Scene::LoadFromMemory: Invalid data");
        return nullptr;
    }

    std::unique_ptr<Scene> scene(new Scene());
    if (!scene->LoadData(data, size))
    {
        return nullptr;
    }

    // Store data for potential re-instantiation
    if (!scene->KeepSceneData(size))
    {
        DEKI_LOG_ERROR("Scene::LoadFromMemory: a copy of the scene (%zu bytes) does not fit in the free memory", size);
        return nullptr;
    }
    memcpy(scene->m_SceneData.Data(), data, size);
    scene->m_IsLoaded = true;

    return scene.release();
}

// =============================================================================
// Instantiation
// =============================================================================

Object* Scene::Instantiate(Scene* targetScene)
{
    return Instantiate(targetScene, 0.0f, 0.0f);
}

Object* Scene::Instantiate(Scene* targetScene, [[maybe_unused]] float x, [[maybe_unused]] float y)
{
    if (!m_IsLoaded || m_SceneData.Empty())
    {
        DEKI_LOG_ERROR("Scene::Instantiate: Scene not loaded");
        return nullptr;
    }

    if (!targetScene)
    {
        DEKI_LOG_ERROR("Scene::Instantiate: Target scene is null");
        return nullptr;
    }

    // Single-root model: spawned objects must live under the target's root,
    // not as a top-level sibling.
    auto& targetObjects = targetScene->GetObjects();
    if (targetObjects.empty())
    {
        DEKI_LOG_ERROR("Scene::Instantiate: Target scene has no root object");
        return nullptr;
    }
    Object* targetRoot = targetObjects[0];

    // Parse the full scene format into a temporary scene
    Scene tempScene;
    SceneFormat::SceneMsgPackParser parser(m_SceneData.Data(), m_SceneData.Count());
    if (!parser.ParseScene(&tempScene))
    {
        DEKI_LOG_ERROR("Scene::Instantiate: Failed to parse scene data");
        return nullptr;
    }

    // Get the first root object
    auto& tempObjects = tempScene.GetObjects();
    if (tempObjects.empty())
    {
        DEKI_LOG_ERROR("Scene::Instantiate: Scene has no root objects");
        return nullptr;
    }

    // Detach root from temp scene so its destructor won't delete it
    Object* root = tempObjects[0];
    tempScene.RemoveObject(root);

    // Apply position offset to the root object's transform
#ifdef DEKI_TRANSFORM_2D
    root->SetLocalPosition(root->GetX() + x, root->GetY() + y);
#endif

    // Fix ownerScene on the entire spawned subtree - LoadObjectFromJson set
    // them to &tempScene, which is about to be destroyed. Do this before
    // AddChild so the propagation check inside AddChild sees consistent state.
    VisitSubtree(root, [targetScene](Object* obj) { obj->SetOwnerScene(targetScene); });

    // Attach under the target's root. The Behaviour lifecycle is picked
    // up via the behaviours cache rebuild on the next frame.
    targetRoot->AddChild(root);
    targetScene->InvalidateComponentsCache();

    // Remap object IDs to avoid duplicates when multiple instances exist
    std::unordered_map<uint32_t, uint32_t> idRemap;
    VisitSubtree(root,
                 [&idRemap](Object* obj)
                 {
                     uint32_t oldId = obj->GetId();
                     uint32_t newId = Object::GenerateId();
                     idRemap[oldId] = newId;
                     obj->SetId(newId);
                 });

    // Update ObjectRef fields to point to remapped IDs
    VisitSubtree(root,
                 [&idRemap](Object* obj)
                 {
                     for (auto* comp : obj->GetComponents())
                     {
                         comp->RemapObjectRefs(idRemap);
                     }
                 });

    // Resolve ObjectRefs immediately so they're available before the next lifecycle tick
    // (some components spawn objects in Start() and need their refs already resolved
    // when their Start() body runs in the same frame).
    const RefIndex index(targetScene, root);
    VisitSubtree(root,
                 [targetScene](Object* obj)
                 {
                     for (auto* comp : obj->GetComponents())
                     {
                         if (!comp->HasRefsResolved())
                         {
                             comp->ResolveObjectRefs(targetScene);
                             comp->MarkRefsResolved();
                         }
                     }
                 });

    return root;
}

// =============================================================================
// Object management
// =============================================================================

void Scene::AddObject(Object* obj)
{
    // Set owner_scene on the entire subtree, not just the root. Loaders that
    // build the tree before adding it (e.g. SceneMsgPackParser::ParseObjectInternal)
    // only call AddChild on descendants - without this, child objects loaded
    // via the runtime MessagePack path would have null owner_scene, breaking
    // any code that walks back up the scene from a child (anything that calls
    // GetOwnerScene() on a non-root object).
    VisitSubtree(obj, [this](Object* o) { o->SetOwnerScene(this); });
    m_Objects.push_back(obj);
    ++Object::s_StructureStamp;
    DEKI_LOG_INTERNAL("Scene::AddObject: Added '%s', objects.size()=%zu, this=%p",
                      obj ? obj->GetName().c_str() : "null", objects.size(), static_cast<void*>(this));
    m_ComponentsCacheDirty = true;
}

Object* Scene::CreateDekiObject(const std::string& name)
{
    Object* obj = new Object(name);
    AddObject(obj);
    return obj;
}

#ifdef DEKI_EDITOR
namespace
{
// Tell the scene's subscriber (editor selection, panel caches, undo history)
// that `obj` and its subtree are about to be freed. Pre-order, so the callback
// sees obj first, then its descendants.
void AnnounceSubtreeDestroy(const Scene* scene, Object* obj)
{
    auto& destroyCallbacks = DestroyCallbackTable();
    auto callbackIt = destroyCallbacks.find(scene);
    if (callbackIt == destroyCallbacks.end() || !callbackIt->second)
    {
        return;
    }
    std::vector<Object*> dying;
    VisitSubtree(obj, [&dying](Object* o) { dying.push_back(o); });
    callbackIt->second(dying);
}
}  // namespace
#endif

namespace
{
void CollectSubtreeIds(const Object* obj, std::unordered_map<uint32_t, uint32_t>& ids)
{
    ids[obj->GetId()] = obj->GetId();
    for (const Object* child : obj->GetChildren())
    {
        CollectSubtreeIds(child, ids);
    }
}

// Mapping an id to itself keeps the id and empties the resolved pointer.
void EmptyObjectRefs(Object* obj, const std::unordered_map<uint32_t, uint32_t>& ids)
{
    for (Component* comp : obj->GetComponents())
    {
        comp->RemapObjectRefs(ids);
    }
    for (Object* child : obj->GetChildren())
    {
        EmptyObjectRefs(child, ids);
    }
}
}  // namespace

void Scene::DestroyDekiObject(Object* obj)
{
    if (!obj || obj->IsPendingDestroy())
    {
        return;
    }

    std::unordered_map<uint32_t, uint32_t> ids;
    CollectSubtreeIds(obj, ids);
    for (Object* root : m_Objects)
    {
        EmptyObjectRefs(root, ids);
    }
    Engine& engine = Engine::GetInstance();
    for (Object* persistent : engine.GetSceneSystem().GetPersistentObjects())
    {
        EmptyObjectRefs(persistent, ids);
    }

    if (engine.GetLifecycleManager()->DeferDestroy(obj))
    {
        obj->MarkPendingDestroy();
        return;
    }
    FinishDestroy(this, obj);
}

void Scene::FinishDestroy(Scene* scene, Object* obj)
{
#ifdef DEKI_EDITOR
    // Notify subscribers before pointers go invalid.
    if (scene)
    {
        AnnounceSubtreeDestroy(scene, obj);
    }
#endif

    obj->RemoveFromParent();
    if (scene)
    {
        scene->RemoveObject(obj);
    }
    if (obj->IsPersistent())
    {
        Engine::GetInstance().GetSceneSystem().ForgetPersistent(obj);
    }
    delete obj;
}

void Scene::RemoveObject(Object* obj)
{
    if (obj)
    {
        obj->SetOwnerScene(nullptr);
    }
    m_Objects.erase(std::remove(m_Objects.begin(), m_Objects.end(), obj), m_Objects.end());
    ++Object::s_StructureStamp;
    m_ComponentsCacheDirty = true;
}

namespace
{
// The first object in obj's subtree that matches, leaving out an object being
// destroyed and everything under it: DestroyDekiObject marks only the
// subtree's root, and the rest goes with it when the phase ends.
template <typename Pred>
Object* FindLiveInSubtree(Object* obj, const Pred& pred)
{
    if (!obj || obj->IsPendingDestroy())
    {
        return nullptr;
    }
    if (pred(obj))
    {
        return obj;
    }
    for (Object* child : obj->GetChildren())
    {
        if (Object* found = FindLiveInSubtree(child, pred))
        {
            return found;
        }
    }
    return nullptr;
}
}  // namespace

Object* Scene::FindDekiObject(const std::string& name)
{
    // Whole tree, like the id overload: every scene has a single "Root", so
    // the root list alone holds nothing else.
    for (auto* obj : m_Objects)
    {
        Object* found = FindLiveInSubtree(obj, [&name](Object* o) { return o->GetName() == name; });
        if (found)
        {
            return found;
        }
    }
    return nullptr;
}

Object* Scene::FindDekiObject(uint32_t id)
{
    if (RefIndex* index = RefIndex::Of(this))
    {
        Object* found = nullptr;
        if (index->Find(id, found))
        {
            return found;
        }
    }
    for (auto* obj : m_Objects)
    {
        Object* found = FindLiveInSubtree(obj, [id](Object* o) { return o->GetId() == id; });
        if (found)
        {
            return found;
        }
    }
    return nullptr;
}

const std::vector<Component*>& Scene::GetActiveComponents()
{
    if (m_ComponentsCacheDirty)
    {
        RebuildComponentsCache();
    }
    return m_ComponentsCache;
}

void Scene::RebuildComponentsCache()
{
    m_ComponentsCache.clear();

    // Inactive objects are skipped along with their whole subtree.
    for (auto* obj : m_Objects)
    {
        VisitActiveSubtree(obj,
                           [this](Object* o)
                           {
                               for (auto* comp : o->GetComponents())
                               {
                                   m_ComponentsCache.push_back(comp);
                               }
                           });
    }

    m_ComponentsCacheDirty = false;
}

// =============================================================================
// Runtime loading (MessagePack for embedded)
// =============================================================================

#ifndef DEKI_EDITOR

bool Scene::LoadData(const uint8_t* data, size_t size)
{
    ClearScene();
    SceneFormat::SceneMsgPackParser parser(data, size);
    bool success = parser.ParseScene(this);
    if (success)
    {
        m_IsLoaded = true;
    }
    return success;
}

#endif  // !DEKI_EDITOR

// =============================================================================
// Editor loading/saving (JSON for human readability)
// =============================================================================

#ifdef DEKI_EDITOR

void Scene::InsertObjectAt(Object* obj, size_t index)
{
    if (!obj)
    {
        return;
    }
    obj->SetOwnerScene(this);

    if (index > m_Objects.size())
    {
        index = m_Objects.size();
    }

    m_Objects.insert(m_Objects.begin() + index, obj);
    ++Object::s_StructureStamp;
    // Note: Do NOT call SortObjectsByOrder() here - we want manual ordering
    m_ComponentsCacheDirty = true;
}

int Scene::GetObjectIndex(Object* obj) const
{
    auto it = std::find(m_Objects.begin(), m_Objects.end(), obj);
    if (it != m_Objects.end())
    {
        return static_cast<int>(std::distance(m_Objects.begin(), it));
    }
    return -1;
}

bool Scene::LoadData(const uint8_t* data, size_t size)
{
    ClearScene();

    try
    {
        std::string jsonStr(reinterpret_cast<const char*>(data), size);
        nlohmann::json json = nlohmann::json::parse(jsonStr);

        // A file from a newer editor is refused whole, not loaded partially: a
        // half-understood scene saved back would lose whatever the newer format
        // carried. Files without the key predate it and are version 1.
        const int32_t fileVersion = json.value(Deki::AuthoredFormat::kVersionKey, 1);
        if (fileVersion > Deki::AuthoredFormat::kSceneVersion)
        {
            DEKI_LOG_ERROR("Scene: file is formatVersion %d but this editor reads up to %d; update the editor",
                           fileVersion, Deki::AuthoredFormat::kSceneVersion);
            ClearScene();
            return false;
        }

        // Scene stores no name or clearColor; CameraComponent holds the clear
        // color.

        if (json.contains("objects"))
        {
            for (const auto& objJson : json["objects"])
            {
                LoadObjectFromJson(objJson);
            }
        }

        // Migration: enforce single-root model
        // If scene has zero or multiple roots, wrap them under a "Root" container
        if (m_Objects.size() != 1)
        {
            Object* root = new Object("Root");
            root->SetOwnerScene(this);
            for (auto* obj : m_Objects)
            {
                root->AddChild(obj);
            }
            m_Objects.clear();
            m_Objects.push_back(root);
            ++Object::s_StructureStamp;
        }

        // Recalculate all world transforms after hierarchy is fully loaded
        for (Object* obj : m_Objects)
        {
#ifdef DEKI_TRANSFORM_2D
            obj->SetLocalPosition(obj->GetX(), obj->GetY());
#endif
        }

        m_IsLoaded = true;
        return true;
    }
    catch (const std::exception& e)
    {
        // A malformed scene is reported with its reason, not just as `false`.
        DEKI_LOG_ERROR("Scene::LoadData: failed to parse scene JSON (%zu bytes): %s", size, e.what());
        ClearScene();
        return false;
    }
}

bool Scene::SaveToFile(const std::string& filePath)
{
    nlohmann::json json;
    json[Deki::AuthoredFormat::kVersionKey] = Deki::AuthoredFormat::kSceneVersion;

    // Scene stores no name or clearColor; CameraComponent holds the clear
    // color.

    json["objects"] = nlohmann::json::array();
    for (const auto* obj : m_Objects)
    {
        if (obj->IsEditorOnly())
        {
            continue;  // Skip editor-only objects
        }
        json["objects"].push_back(SaveObjectToJson(obj));
    }

    // Atomic: a scene is the user's only copy of this work, so the write must
    // never be able to truncate it and then fail. See AtomicWriteTextFile.
    return AtomicWriteTextFile(filePath, json.dump(2));
}

bool Scene::LoadFromFile(const std::string& filePath)
{
    std::ifstream file(filePath);
    if (!file.is_open())
    {
        return false;
    }

    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    return LoadData(reinterpret_cast<const uint8_t*>(content.data()), content.size());
}

std::string Scene::SaveToJsonString()
{
    nlohmann::json json;
    json[Deki::AuthoredFormat::kVersionKey] = Deki::AuthoredFormat::kSceneVersion;

    // Scene stores no name or clearColor; CameraComponent holds the clear
    // color.

    json["objects"] = nlohmann::json::array();
    for (const auto* obj : m_Objects)
    {
        if (obj->IsEditorOnly())
        {
            continue;  // Skip editor-only objects
        }
        json["objects"].push_back(SaveObjectToJson(obj));
    }

    return json.dump();
}

bool Scene::LoadFromJsonString(const std::string& jsonStr)
{
    return LoadData(reinterpret_cast<const uint8_t*>(jsonStr.data()), jsonStr.size());
}

nlohmann::json Scene::TransformToJson(const Object* obj)
{
    nlohmann::json t = nlohmann::json::object();
#ifdef DEKI_TRANSFORM_2D
    t["x"] = obj->GetX();
    t["y"] = obj->GetY();
    t["rotation"] = obj->GetLocalRotation();
    t["scaleX"] = obj->GetScaleX();
    t["scaleY"] = obj->GetScaleY();
#ifdef DEKI_TRANSFORM_3D
    // Written only when set, so a 2D project's file carries no depth keys,
    // and a 2D device skips the keys it does not know.
    if (obj->GetZ() != 0.0f)
    {
        t["z"] = obj->GetZ();
    }
    if (obj->GetRotationX() != 0.0f)
    {
        t["rotationX"] = obj->GetRotationX();
    }
    if (obj->GetRotationY() != 0.0f)
    {
        t["rotationY"] = obj->GetRotationY();
    }
    if (obj->GetScaleZ() != 1.0f)
    {
        t["scaleZ"] = obj->GetScaleZ();
    }
#endif
#endif
    return t;
}

void Scene::TransformFromJson([[maybe_unused]] Object* obj, [[maybe_unused]] const nlohmann::json& t)
{
#ifdef DEKI_TRANSFORM_2D
    if (!t.is_object())
    {
        return;
    }
    obj->SetLocalPosition(t.value("x", 0.0f), t.value("y", 0.0f));
    obj->SetRotation(t.value("rotation", 0.0f));
    obj->SetScale(t.value("scaleX", 1.0f), t.value("scaleY", 1.0f));
#ifdef DEKI_TRANSFORM_3D
    obj->SetZ(t.value("z", 0.0f));
    obj->SetRotationX(t.value("rotationX", 0.0f));
    obj->SetRotationY(t.value("rotationY", 0.0f));
    obj->SetScaleZ(t.value("scaleZ", 1.0f));
#endif
#endif
}

std::vector<const PropertyInfo*> Scene::AllProperties(const ComponentMeta& meta)
{
    // The chain from this type up to its root, then walked root first. Capped
    // well above any real hierarchy, so a corrupt base id cannot loop.
    std::vector<const ComponentMeta*> chain;
    auto& registry = ComponentRegistry::Instance();
    for (const ComponentMeta* m = &meta; m && chain.size() < 16;
         m = m->baseTypeId != 0 ? registry.GetMeta(m->baseTypeId) : nullptr)
    {
        chain.push_back(m);
    }
    std::vector<const PropertyInfo*> out;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
    {
        for (int i = 0; i < (*it)->propertyCount; ++i)
        {
            out.push_back(&(*it)->properties[i]);
        }
    }
    return out;
}

const PropertyInfo* Scene::FindProperty(const ComponentMeta& meta, const std::string& name)
{
    for (const PropertyInfo* prop : AllProperties(meta))
    {
        if (prop->name && name == prop->name)
        {
            return prop;
        }
    }
    return nullptr;
}

nlohmann::json Scene::ComponentPropertiesToJson(const Component* comp, const ComponentMeta& meta)
{
    nlohmann::json props = nlohmann::json::object();
    if (!comp)
    {
        return props;
    }

    for (const PropertyInfo* prop : AllProperties(meta))
    {
        nlohmann::json value = PropertyToJson(comp, *prop);
        if (!value.is_discarded())
        {
            props[prop->name] = std::move(value);
        }
    }
    return props;
}

nlohmann::json Scene::ComponentDefaultsToJson(const ComponentMeta& meta)
{
    if (meta.isAbstract || !meta.createFunc)
    {
        return nullptr;
    }
    Component* comp = meta.createFunc();
    if (!comp)
    {
        return nullptr;
    }
    nlohmann::json props = ComponentPropertiesToJson(comp, meta);
    delete comp;
    return props;
}

nlohmann::json Scene::SaveObjectToJson(const Object* obj) const
{
    nlohmann::json json;

    json["id"] = obj->GetId();
    json["name"] = obj->GetName();
    json["active"] = obj->IsActive();

#ifdef DEKI_TRANSFORM_2D
    json["transform"] = TransformToJson(obj);
    // A Screen Anchor sets the position from the screen size, so the file
    // keeps 0 rather than the position on whichever screen the editor showed.
    if (obj->HasComponent<ScreenAnchor>())
    {
        json["transform"]["x"] = 0.0f;
        json["transform"]["y"] = 0.0f;
    }
#endif

    // Scene instance: save only the link + collected overrides
    if (obj->IsSceneInstance())
    {
        json["instance"] = obj->GetSourceSceneGuid();

        // Collect overrides by diffing current state against source
        nlohmann::json overrides = nlohmann::json::array();
        if (!TryCollectOverrides(obj, obj, overrides))
        {
            // No source to diff against right now. Keep the overrides the
            // instance was loaded with rather than writing none, which would
            // lose them for good.
            overrides = nlohmann::json::parse(obj->GetInstanceOverridesJson(), nullptr, false);
            if (overrides.is_discarded() || !overrides.is_array())
            {
                overrides = nlohmann::json::array();
            }
            DEKI_LOG_WARNING("Scene: the source of instance '%s' (%s) could not be loaded; its overrides "
                             "were saved as they were loaded",
                             obj->GetName().c_str(), obj->GetSourceSceneGuid().c_str());
        }
        if (!overrides.empty())
        {
            json["overrides"] = overrides;
            // Also store back on the object for display purposes
            const_cast<Object*>(obj)->SetInstanceOverridesJson(overrides.dump());
        }
        return json;
    }

    // Save components
    json["components"] = nlohmann::json::array();
    auto& registry = ComponentRegistry::Instance();

    for (const auto* comp : obj->GetComponents())
    {
        nlohmann::json compJson;

        // MissingComponent - write back preserved type name and JSON properties
        if (comp->GetType() == MissingComponent::kStaticType)
        {
            auto* missing = static_cast<const MissingComponent*>(comp);
            compJson["type"] = missing->typeName;
            compJson["properties"] = missing->jsonProperties;
            json["components"].push_back(compJson);
            continue;
        }

        const ComponentMeta* meta = registry.GetMeta(comp->GetType());

        if (meta)
        {
            compJson["type"] = meta->serializedName;
            compJson["properties"] = nlohmann::json::object();

            // Every base class's first (sortingOrder from RendererComponent),
            // however deep, then its own.
            for (const PropertyInfo* prop : AllProperties(*meta))
            {
                SavePropertyToJson(comp, *prop, compJson["properties"]);
            }

            // Forward-compat: re-emit any property keys captured on load that
            // weren't recognised by the current metadata. Skip any that have
            // since become known (a hot-reloaded DLL added them).
            auto& table = UnknownPropsTable();
            auto it = table.find(comp);
            if (it != table.end())
            {
                for (const auto& kv : it->second)
                {
                    if (!compJson["properties"].contains(kv.first))
                    {
                        compJson["properties"][kv.first] = kv.second;
                    }
                }
            }
        }
        else
        {
            compJson["type"] = "Unknown";
            compJson["typeId"] = comp->GetType();
        }

        json["components"].push_back(compJson);
    }

    // Save children recursively
    json["children"] = nlohmann::json::array();
    for (const auto* child : obj->GetChildren())
    {
        if (child->IsEditorOnly())
        {
            continue;  // Skip editor-only objects
        }
        json["children"].push_back(SaveObjectToJson(child));
    }

    return json;
}

nlohmann::json Scene::PropertyToJson(const Component* comp, const PropertyInfo& prop)
{
    nlohmann::json out(nlohmann::json::value_t::discarded);
    switch (prop.type)
    {
        case PropertyType::Int8:
            out = static_cast<int32_t>(GetPropertyValue<int8_t>(comp, prop));
            break;
        case PropertyType::Int16:
            out = static_cast<int32_t>(GetPropertyValue<int16_t>(comp, prop));
            break;
        case PropertyType::Int32: out = GetPropertyValue<int32_t>(comp, prop); break;
        case PropertyType::Int64: out = GetPropertyValue<int64_t>(comp, prop); break;
        case PropertyType::UInt8:
            out = static_cast<int32_t>(GetPropertyValue<uint8_t>(comp, prop));
            break;
        case PropertyType::UInt16:
            out = static_cast<int32_t>(GetPropertyValue<uint16_t>(comp, prop));
            break;
        case PropertyType::UInt32: out = GetPropertyValue<uint32_t>(comp, prop); break;
        case PropertyType::UInt64: out = GetPropertyValue<uint64_t>(comp, prop); break;
        case PropertyType::Float: out = GetPropertyValue<float>(comp, prop); break;
        case PropertyType::Double: out = GetPropertyValue<double>(comp, prop); break;
        case PropertyType::Bool: out = GetPropertyValue<bool>(comp, prop); break;
        case PropertyType::String: out = GetPropertyValue<std::string>(comp, prop); break;
        case PropertyType::Color:
        {
            // "#RRGGBBAA". A packed number is unreadable in a diff and freezes
            // the channel order into every saved file. The compiled scene the
            // device loads keeps the packed form: that is build output.
            char hex[10];
            ColorToHex(GetPropertyRef<Deki::Color>(comp, prop), hex);
            out = hex;
        }
        break;
        case PropertyType::Enum:
        {
            // Use enumSize to read the correct number of bytes
            int32_t enumValue = 0;
            switch (prop.enumSize)
            {
                case 1: enumValue = static_cast<int32_t>(GetPropertyValue<uint8_t>(comp, prop)); break;
                case 2: enumValue = static_cast<int32_t>(GetPropertyValue<uint16_t>(comp, prop)); break;
                default: enumValue = GetPropertyValue<int32_t>(comp, prop); break;
            }
            // Write the enumerator's NAME. A bare number would mean whatever sat
            // at that position when the file was written, so appending to an
            // enum, or reordering one, would silently change every saved scene.
            // The name survives both. A value the enum does not declare has no
            // name to write, so it falls back to the number rather than being
            // lost.
            if (const char* enumName = EnumNameForValue(prop, enumValue))
            {
                out = enumName;
            }
            else
            {
                out = enumValue;
            }
            break;
        }
        case PropertyType::ObjectRef:
        {
            const ObjectRefBase& ref = GetPropertyRef<ObjectRefBase>(comp, prop);
            if (ref.componentTypeId != 0)
            {
                out = nlohmann::json{ { "id", ref.id }, { "typeId", ref.componentTypeId } };
            }
            else
            {
                out = ref.id;
            }
            break;
        }
        case PropertyType::Array:
        {
            // Serialize array based on element type
            nlohmann::json arr = nlohmann::json::array();
            const void* ptr = reinterpret_cast<const char*>(comp) + prop.offset;

            switch (prop.elementType)
            {
                case PropertyType::String:
                {
                    const auto& vec = *reinterpret_cast<const std::vector<std::string>*>(ptr);
                    for (const auto& str : vec)
                    {
                        arr.push_back(str);
                    }
                    break;
                }
                case PropertyType::Int32:
                {
                    const auto& vec = *reinterpret_cast<const std::vector<int32_t>*>(ptr);
                    for (auto v : vec)
                    {
                        arr.push_back(v);
                    }
                    break;
                }
                case PropertyType::Float:
                {
                    const auto& vec = *reinterpret_cast<const std::vector<float>*>(ptr);
                    for (auto v : vec)
                    {
                        arr.push_back(v);
                    }
                    break;
                }
                case PropertyType::Bool:
                {
                    const auto& vec = *reinterpret_cast<const std::vector<bool>*>(ptr);
                    for (auto v : vec)
                    {
                        arr.push_back(v);
                    }
                    break;
                }
                case PropertyType::ObjectRef:
                {
                    const auto& vec = *reinterpret_cast<const std::vector<ObjectRefBase>*>(ptr);
                    for (const auto& ref : vec)
                    {
                        if (ref.componentTypeId != 0)
                        {
                            arr.push_back(nlohmann::json{ { "id", ref.id }, { "typeId", ref.componentTypeId } });
                        }
                        else
                        {
                            arr.push_back(ref.id);
                        }
                    }
                    break;
                }
                default: break;
            }
            out = arr;
            break;
        }
        case PropertyType::AssetRef:
        {
            // AssetRef stores GUID in the guid field, and optionally source for derived assets
            const Deki::AssetRefBase& ref = GetPropertyRef<Deki::AssetRefBase>(comp, prop);
            if (ref.source.empty())
            {
                // Backward compatible: simple string if no source
                out = ref.guid;
            }
            else
            {
                // Store both guid and source
                nlohmann::json obj;
                obj["guid"] = ref.guid;
                obj["source"] = ref.source;
                out = obj;
            }
            break;
        }
        case PropertyType::Vector2:
        {
            const Vector2* ptr = reinterpret_cast<const Vector2*>(reinterpret_cast<const char*>(comp) + prop.offset);
            out = nlohmann::json::array({ ptr->x, ptr->y });
            break;
        }
        case PropertyType::Vector3:
        {
            const Vector3* ptr = reinterpret_cast<const Vector3*>(reinterpret_cast<const char*>(comp) + prop.offset);
            out = nlohmann::json::array({ ptr->x, ptr->y, ptr->z });
            break;
        }
        default: break;
    }
    return out;
}

void Scene::SavePropertyToJson(const Component* comp, const PropertyInfo& prop, nlohmann::json& propsJson) const
{
    nlohmann::json value = PropertyToJson(comp, prop);
    if (!value.is_discarded())
    {
        propsJson[prop.name] = std::move(value);
    }
}

Object* Scene::LoadObjectFromJson(const nlohmann::json& json)
{
    std::string name = json.value("name", "DekiObject");
    Object* obj = CreateDekiObject(name);

    // Restore saved object ID to preserve ObjectRef references
    if (json.contains("id"))
    {
        obj->SetId(json["id"].get<uint32_t>());
    }

    obj->SetActive(json.value("active", true));
    // sortingOrder loads with RendererComponent's properties.

#ifdef DEKI_TRANSFORM_2D
    if (json.contains("transform"))
    {
        TransformFromJson(obj, json["transform"]);
    }
#endif

    // Scene instance: set source GUID and expand from source file
    if (json.contains("instance") && json["instance"].is_string())
    {
        obj->SetSourceSceneGuid(json["instance"].get<std::string>());
        if (json.contains("overrides"))
        {
            obj->SetInstanceOverridesJson(json["overrides"].dump());
        }
        if (!ExpandInstance(obj))
        {
            DEKI_LOG_ERROR("Scene: Failed to expand instance '%s' (source GUID: %s)", name.c_str(),
                           obj->GetSourceSceneGuid().c_str());
        }
        // Preserve the saved name (ExpandInstance overwrites with source root's name,
        // but the user may have renamed the instance)
        obj->SetName(name);
        return obj;
    }

    // Load components, after any registered format migration has rewritten them
    auto& registry = ComponentRegistry::Instance();
    if (json.contains("components"))
    {
        nlohmann::json components = json["components"];
        RunComponentsMigrations(components);
        for (const auto& compJson : components)
        {
            std::string typeName = compJson.value("type", "");
            Component* comp = Internal::AddComponentByName(*obj, typeName);

            if (comp)
            {
                // Load properties using reflection
                const ComponentMeta* meta =
                    registry.GetMeta(comp->GetType());  // not typeName: a former name resolves to the current type
                if (meta && compJson.contains("properties"))
                {
                    // Every base class's first, however deep, then its own.
                    for (const PropertyInfo* prop : AllProperties(*meta))
                    {
                        LoadPropertyFromJson(comp, *prop, compJson["properties"]);
                    }

                    // Forward-compat: stash any property keys the current metadata
                    // doesn't know about, so a hot-reloaded DLL with new fields can
                    // pick them up on the next save+load. Stored in a side-table
                    // so Component's ABI stays unchanged for plugin DLLs.
                    std::unordered_set<std::string> known;
                    // A DEKI_RENAMED_FROM alias is a known key too - read by
                    // LoadPropertyFromJson when the current name is absent - and
                    // that case is recorded as legacy so a check can ask for a
                    // re-save. A file carrying both keys is fine: the new one won.
                    for (const PropertyInfo* propPtr : AllProperties(*meta))
                    {
                        const PropertyInfo& p = *propPtr;
                        if (!p.name)
                        {
                            continue;
                        }
                        known.insert(p.name);
                        if (p.renamedFrom && *p.renamedFrom)
                        {
                            known.insert(p.renamedFrom);
                            const auto& props = compJson["properties"];
                            if (props.contains(p.renamedFrom) && !props.contains(p.name))
                            {
                                LegacyPropsLog().emplace_back(meta->name ? meta->name : "<unnamed>", p.renamedFrom);
                            }
                        }
                    }

                    UnknownProps unknownsForComp;
                    for (auto it = compJson["properties"].begin(); it != compJson["properties"].end(); ++it)
                    {
                        if (known.find(it.key()) == known.end())
                        {
                            unknownsForComp[it.key()] = it.value();
                        }
                    }
                    if (!unknownsForComp.empty())
                    {
                        auto& log = UnknownPropsLog();
                        for (const auto& kv : unknownsForComp)
                        {
                            log.emplace_back(meta->name ? meta->name : "<unnamed>", kv.first);
                        }
                        UnknownPropsTable()[comp] = std::move(unknownsForComp);
                    }
                    else
                    {
                        UnknownPropsTable().erase(comp);
                    }
                }
            }
            else if (!typeName.empty() && typeName != "Unknown")
            {
                // Component type not found - create MissingComponent to preserve data
                auto* missing = new MissingComponent();
                missing->typeName = typeName;
                missing->originalTypeId = HashString(typeName.c_str());
                if (compJson.contains("properties"))
                {
                    missing->jsonProperties = compJson["properties"];
                }
                Internal::AttachComponent(*obj, missing);
            }
        }
    }

    // Load children recursively
    if (json.contains("children"))
    {
        for (const auto& childJson : json["children"])
        {
            Object* child = LoadObjectFromJson(childJson);
            if (child)
            {
                // Remove from root objects list
                RemoveObject(child);
                child->SetOwnerScene(this);
                obj->AddChild(child);
                // Update world transform now that parent is set
#ifdef DEKI_TRANSFORM_2D
                child->SetLocalPosition(child->GetX(), child->GetY());
#endif
            }
        }
    }

    return obj;
}

Object* Scene::DuplicateObject(const Object* source)
{
    if (!source)
    {
        return nullptr;
    }

    nlohmann::json objJson = SaveObjectToJson(source);
    Object* cloned = LoadObjectFromJson(objJson);
    if (cloned)
    {
        // LoadObjectFromJson adds to root objects list, remove it
        RemoveObject(cloned);
        cloned->SetOwnerScene(this);

        // The JSON round-trip copies ids too, so the whole copy gets fresh
        // ids, or two objects would answer to one id. Its references to
        // objects inside it move to the copies, as spawning a prefab does.
        // References out of the copy keep pointing where the original's did.
        std::unordered_map<uint32_t, uint32_t> idRemap;
        VisitSubtree(cloned,
                     [&idRemap](Object* obj)
                     {
                         const uint32_t newId = Object::GenerateId();
                         idRemap[obj->GetId()] = newId;
                         obj->SetId(newId);
                     });
        VisitSubtree(cloned,
                     [&idRemap](Object* obj)
                     {
                         for (auto* comp : obj->GetComponents())
                         {
                             comp->RemapObjectRefs(idRemap);
                         }
                     });
    }
    return cloned;
}

void Scene::LoadPropertyFromJson(Component* comp, const PropertyInfo& prop, const nlohmann::json& propsJson)
{
    PropertyFromJsonObject(comp, prop, propsJson);
}

bool Scene::PropertyFromJsonObject(Component* comp, const PropertyInfo& prop, const nlohmann::json& propsJson)
{
    if (!prop.name || !propsJson.is_object())
    {
        return false;
    }

    // The current name wins; a file from before a rename is read through the
    // DEKI_RENAMED_FROM alias and written back under the current name on save.
    const char* key = prop.name;
    if (!propsJson.contains(key))
    {
        if (!prop.renamedFrom || !*prop.renamedFrom || !propsJson.contains(prop.renamedFrom))
        {
            return false;
        }
        key = prop.renamedFrom;
    }

    return PropertyFromJson(comp, prop, propsJson[key]);
}

bool Scene::PropertyFromJson(Component* comp, const PropertyInfo& prop, const nlohmann::json& value)
{
    bool ok = false;
    switch (prop.type)
    {
        case PropertyType::Int8:
            if (value.is_number_integer())
            {
                SetPropertyValue<int8_t>(comp, prop, static_cast<int8_t>(value.get<int32_t>()));
                ok = true;
            }
            break;
        case PropertyType::Int16:
            if (value.is_number_integer())
            {
                SetPropertyValue<int16_t>(comp, prop, static_cast<int16_t>(value.get<int32_t>()));
                ok = true;
            }
            break;
        case PropertyType::Int32:
            if (value.is_number_integer())
            {
                SetPropertyValue<int32_t>(comp, prop, value.get<int32_t>());
                ok = true;
            }
            break;
        case PropertyType::Int64:
            if (value.is_number_integer())
            {
                SetPropertyValue<int64_t>(comp, prop, value.get<int64_t>());
                ok = true;
            }
            break;
        case PropertyType::UInt8:
            if (value.is_number_integer())
            {
                SetPropertyValue<uint8_t>(comp, prop, static_cast<uint8_t>(value.get<int32_t>()));
                ok = true;
            }
            break;
        case PropertyType::UInt16:
            if (value.is_number_integer())
            {
                SetPropertyValue<uint16_t>(comp, prop, static_cast<uint16_t>(value.get<int32_t>()));
                ok = true;
            }
            break;
        case PropertyType::UInt32:
            if (value.is_number_unsigned())
            {
                SetPropertyValue<uint32_t>(comp, prop, value.get<uint32_t>());
                ok = true;
            }
            break;
        case PropertyType::UInt64:
            if (value.is_number_unsigned())
            {
                SetPropertyValue<uint64_t>(comp, prop, value.get<uint64_t>());
                ok = true;
            }
            break;
        case PropertyType::Float:
            if (value.is_number())
            {
                SetPropertyValue<float>(comp, prop, value.get<float>());
                ok = true;
            }
            break;
        case PropertyType::Double:
            if (value.is_number())
            {
                SetPropertyValue<double>(comp, prop, value.get<double>());
                ok = true;
            }
            break;
        case PropertyType::Bool:
            if (value.is_boolean())
            {
                SetPropertyValue<bool>(comp, prop, value.get<bool>());
                ok = true;
            }
            break;
        case PropertyType::String:
            if (value.is_string())
            {
                SetPropertyValue<std::string>(comp, prop, value.get<std::string>());
                ok = true;
            }
            break;
        case PropertyType::Color:
            // "#RRGGBBAA". A malformed string keeps the field's default rather
            // than silently turning it black.
            if (value.is_string())
            {
                Deki::Color parsed;
                if (ColorFromHex(value.get<std::string>().c_str(), parsed))
                {
                    GetPropertyRef<Deki::Color>(comp, prop) = parsed;
                    ok = true;
                }
                else
                {
                    DEKI_LOG_WARNING("Scene: '%s' is not a colour like #RRGGBBAA on property '%s'",
                                     value.get<std::string>().c_str(), prop.name);
                }
            }
            else if (value.is_array() && value.size() == 4)
            {
                Deki::Color& c = GetPropertyRef<Deki::Color>(comp, prop);
                uint8_t channel[4];
                bool bytes = true;
                for (int i = 0; i < 4; ++i)
                {
                    bytes = bytes && value[i].is_number_integer() && value[i].get<int>() >= 0 && value[i].get<int>() <= 255;
                    channel[i] = bytes ? static_cast<uint8_t>(value[i].get<int>()) : 0;
                }
                if (bytes)
                {
                    c = Deki::Color(channel[0], channel[1], channel[2], channel[3]);
                    ok = true;
                }
            }
            break;
        case PropertyType::Enum:
        {
            // Both forms are accepted: the NAME, which is what the editor
            // writes, and a bare number, which older files hold. An unknown
            // name leaves the field at its default rather than guessing.
            bool haveValue = false;
            int32_t intVal = 0;
            if (value.is_string())
            {
                const std::string name = value.get<std::string>();
                haveValue = EnumValueForName(prop, name.c_str(), intVal);
                if (!haveValue)
                {
                    DEKI_LOG_WARNING("Scene: '%s' is not a value of enum property '%s'; leaving the default",
                                     name.c_str(), prop.name);
                }
            }
            else if (value.is_number_integer())
            {
                intVal = value.get<int32_t>();
                haveValue = true;
            }
            ok = haveValue;
            if (haveValue)
            {
                // Use enumSize to write the correct number of bytes
                switch (prop.enumSize)
                {
                    case 1: SetPropertyValue<uint8_t>(comp, prop, static_cast<uint8_t>(intVal)); break;
                    case 2: SetPropertyValue<uint16_t>(comp, prop, static_cast<uint16_t>(intVal)); break;
                    default: SetPropertyValue<int32_t>(comp, prop, intVal); break;
                }
            }
            break;
        }
        case PropertyType::ObjectRef:
        {
            ObjectRefBase& ref = GetPropertyRef<ObjectRefBase>(comp, prop);
            if (value.is_object())
            {
                ref.id = value.value("id", 0u);
                ref.componentTypeId = LegacyComponentTypeId(value.value("typeId", 0u));
                ok = true;
            }
            else if (value.is_number_unsigned() || value.is_number_integer())
            {
                ref.id = value.get<uint32_t>();
                ref.componentTypeId = 0;
                ok = true;
            }
            if (ok)
            {
                ref.resolved = nullptr;
            }
            break;
        }
        case PropertyType::Array:
            // Deserialize array based on element type
            if (value.is_array())
            {
                void* ptr = reinterpret_cast<char*>(comp) + prop.offset;
                ok = true;

                switch (prop.elementType)
                {
                    case PropertyType::String:
                    {
                        auto& vec = *reinterpret_cast<std::vector<std::string>*>(ptr);
                        vec.clear();
                        for (const auto& item : value)
                        {
                            if (item.is_string())
                            {
                                vec.push_back(item.get<std::string>());
                            }
                        }
                        break;
                    }
                    case PropertyType::Int32:
                    {
                        auto& vec = *reinterpret_cast<std::vector<int32_t>*>(ptr);
                        vec.clear();
                        for (const auto& item : value)
                        {
                            if (item.is_number_integer())
                            {
                                vec.push_back(item.get<int32_t>());
                            }
                        }
                        break;
                    }
                    case PropertyType::Float:
                    {
                        auto& vec = *reinterpret_cast<std::vector<float>*>(ptr);
                        vec.clear();
                        for (const auto& item : value)
                        {
                            if (item.is_number())
                            {
                                vec.push_back(item.get<float>());
                            }
                        }
                        break;
                    }
                    case PropertyType::Bool:
                    {
                        auto& vec = *reinterpret_cast<std::vector<bool>*>(ptr);
                        vec.clear();
                        for (const auto& item : value)
                        {
                            if (item.is_boolean())
                            {
                                vec.push_back(item.get<bool>());
                            }
                        }
                        break;
                    }
                    case PropertyType::ObjectRef:
                    {
                        auto& vec = *reinterpret_cast<std::vector<ObjectRefBase>*>(ptr);
                        vec.clear();
                        for (const auto& item : value)
                        {
                            ObjectRefBase ref;
                            ref.resolved = nullptr;
                            if (item.is_object())
                            {
                                ref.id = item.value("id", 0u);
                                ref.componentTypeId = LegacyComponentTypeId(item.value("typeId", 0u));
                            }
                            else if (item.is_number_unsigned() || item.is_number_integer())
                            {
                                ref.id = item.get<uint32_t>();
                                ref.componentTypeId = 0;
                            }
                            vec.push_back(ref);
                        }
                        break;
                    }
                    default: break;
                }
            }
            break;
        case PropertyType::AssetRef:
        {
            // AssetRef stores GUID in the guid field, and optionally source for derived assets
            Deki::AssetRefBase& ref = GetPropertyRef<Deki::AssetRefBase>(comp, prop);
            if (value.is_string())
            {
                // Backward compatible: simple string (no source)
                ref.guid = value.get<std::string>();
                ref.source.clear();
                ok = true;
            }
            else if (value.is_object())
            {
                // Object with guid and source
                ref.guid = value.value("guid", "");
                ref.source = value.value("source", "");
                ok = true;
            }
            else if (value.is_null())
            {
                // No asset.
                ref.guid.clear();
                ref.source.clear();
                ok = true;
            }
            if (ok)
            {
                ref.ptr = nullptr;  // Will be loaded on play
                ref.loadAttempted = false;
            }
            break;
        }
        case PropertyType::Vector2:
            if (value.is_array() && value.size() >= 2)
            {
                Vector2* ptr = reinterpret_cast<Vector2*>(reinterpret_cast<char*>(comp) + prop.offset);
                ptr->x = value[0].get<float>();
                ptr->y = value[1].get<float>();
                ok = true;
            }
            break;
        case PropertyType::Vector3:
            if (value.is_array() && value.size() >= 3)
            {
                Vector3* ptr = reinterpret_cast<Vector3*>(reinterpret_cast<char*>(comp) + prop.offset);
                ptr->x = value[0].get<float>();
                ptr->y = value[1].get<float>();
                ptr->z = value[2].get<float>();
                ok = true;
            }
            break;
        default: break;
    }
    return ok;
}

// =============================================================================
// Scene Instance support
// =============================================================================

std::function<std::string(const std::string& guid)> Scene::s_GuidToPathResolver;

// Static set to detect circular instance references during expansion
static DEKI_THREAD_LOCAL std::set<std::string> s_ExpandingGuids;

bool Scene::ExpandInstance(Object* instanceObj)
{
    if (!instanceObj || !instanceObj->IsSceneInstance())
    {
        return false;
    }

    const std::string& guid = instanceObj->GetSourceSceneGuid();

    // Circular reference detection
    if (s_ExpandingGuids.count(guid))
    {
        DEKI_LOG_ERROR("Scene::ExpandInstance: Circular reference detected for GUID '%s'", guid.c_str());
        return false;
    }

    if (!s_GuidToPathResolver)
    {
        DEKI_LOG_ERROR("Scene::ExpandInstance: No GUID resolver set");
        return false;
    }

    std::string sourcePath = s_GuidToPathResolver(guid);
    if (sourcePath.empty())
    {
        DEKI_LOG_ERROR("Scene::ExpandInstance: Could not resolve GUID '%s' to path", guid.c_str());
        return false;
    }

    // Load source scene
    s_ExpandingGuids.insert(guid);

    Scene sourceScene;
    bool loaded = sourceScene.LoadFromFile(sourcePath);

    if (!loaded)
    {
        s_ExpandingGuids.erase(guid);
        DEKI_LOG_ERROR("Scene::ExpandInstance: Failed to load source scene '%s'", sourcePath.c_str());
        return false;
    }

    // Determine which objects to clone from source scene
    // Single-root: skip root wrapper, clone its children directly
    // but copy root's components onto the instance object
    auto& sourceRoots = sourceScene.GetObjects();
    bool isSingleRoot = (sourceRoots.size() == 1);
    std::vector<Object*> objectsToClone;

    if (isSingleRoot)
    {
        // Use the source scene's root name for the instance
        instanceObj->SetName(sourceRoots[0]->GetName());

        // Copy root's components onto the instance object so they aren't lost
        nlohmann::json rootJson = sourceScene.SaveObjectToJson(sourceRoots[0]);
        if (rootJson.contains("components"))
        {
            auto& registry = ComponentRegistry::Instance();
            for (const auto& compJson : rootJson["components"])
            {
                std::string typeName = compJson.value("type", "");
                Component* comp = Internal::AddComponentByName(*instanceObj, typeName);
                if (comp)
                {
                    const ComponentMeta* meta =
                        registry.GetMeta(comp->GetType());  // not typeName: a former name resolves to the current type
                    if (meta && compJson.contains("properties"))
                    {
                        for (const PropertyInfo* prop : AllProperties(*meta))
                        {
                            LoadPropertyFromJson(comp, *prop, compJson["properties"]);
                        }
                    }
                }
                else if (!typeName.empty() && typeName != "Unknown")
                {
                    auto* missing = new MissingComponent();
                    missing->typeName = typeName;
                    missing->originalTypeId = HashString(typeName.c_str());
                    if (compJson.contains("properties"))
                    {
                        missing->jsonProperties = compJson["properties"];
                    }
                    Internal::AttachComponent(*instanceObj, missing);
                }
            }
        }

        for (auto* child : sourceRoots[0]->GetChildren())
        {
            objectsToClone.push_back(child);
        }
    }
    else
    {
        for (auto* root : sourceRoots)
        {
            objectsToClone.push_back(root);
        }
    }

    // Accumulated ID remap across all cloned children (needed for instance root ObjectRefs)
    std::unordered_map<uint32_t, uint32_t> idRemap;

    // Single-root: the source root collapses into the instance object itself
    // (its components were copied above, its children are cloned below). Any
    // ObjectRef inside the source pointing to the source root must remap to
    // the instance object's id.
    if (isSingleRoot)
    {
        idRemap[sourceRoots[0]->GetId()] = instanceObj->GetId();
    }

    // Clone source objects: serialize to JSON, then deserialize as child
    // Every id already in use in this scene, so the deterministic ids assigned
    // to the clones below never collide. Collected ONCE here.
    std::unordered_set<uint32_t> usedIds;
    for (auto* root : GetObjects())
    {
        VisitSubtree(root, [&usedIds](Object* o) { usedIds.insert(o->GetId()); });
    }

    for (auto* sourceObj : objectsToClone)
    {
        nlohmann::json objJson = sourceScene.SaveObjectToJson(sourceObj);
        Object* cloned = LoadObjectFromJson(objJson);
        if (cloned)
        {
            // Remove from root objects list (LoadObjectFromJson adds it there)
            RemoveObject(cloned);
            cloned->SetOwnerScene(this);
            instanceObj->AddChild(cloned);
#ifdef DEKI_TRANSFORM_2D
            cloned->SetLocalPosition(cloned->GetX(), cloned->GetY());
#endif

            // Mark all cloned objects as part of instance
            VisitSubtree(cloned, [](Object* o) { o->SetPartOfInstance(true); });

            // Remap object IDs to avoid duplicates across instances
            // Use deterministic IDs so external ObjectRefs pointing into this
            // instance remain valid across save/load (hot reload, play mode).
            // usedIds was collected once, before this loop.
            const uint32_t instanceRootId = instanceObj->GetId();
            VisitSubtree(cloned,
                         [&](Object* obj)
                         {
                             uint32_t oldId = obj->GetId();
                             uint32_t newId = Object::GenerateDeterministicId(instanceRootId, oldId);
                             uint32_t salt = 0;
                             while (usedIds.count(newId))
                             {
                                 newId = Object::GenerateDeterministicId(newId, ++salt);
                             }
                             usedIds.insert(newId);
                             idRemap[oldId] = newId;
                             obj->SetId(newId);
                         });

            // Update ObjectRef fields to point to remapped IDs
            VisitSubtree(cloned,
                         [&idRemap](Object* obj)
                         {
                             for (auto* comp : obj->GetComponents())
                             {
                                 comp->RemapObjectRefs(idRemap);
                             }
                         });

            // Resolve ObjectRefs so .resolved pointers are set immediately
            // Don't MarkRefsResolved() - let ProcessInternalAwake() handle that
            // so it also resolves AssetRefs (sprite textures, etc.)
            VisitSubtree(cloned,
                         [this](Object* obj)
                         {
                             for (auto* comp : obj->GetComponents())
                             {
                                 comp->ResolveObjectRefs(this);
                             }
                         });
        }
    }

    // Remap and resolve ObjectRefs on instance object's own components
    // (copied from single-root source; their ObjectRefs reference child IDs that were remapped)
    // Don't MarkRefsResolved() - let ProcessInternalAwake() resolve AssetRefs too
    if (isSingleRoot && !instanceObj->GetComponents().empty())
    {
        for (auto* comp : instanceObj->GetComponents())
        {
            comp->RemapObjectRefs(idRemap);
            comp->ResolveObjectRefs(this);
        }
    }

    // Apply overrides if any
    const std::string& overridesStr = instanceObj->GetInstanceOverridesJson();
    if (!overridesStr.empty())
    {
        try
        {
            nlohmann::json overrides = nlohmann::json::parse(overridesStr);
            ApplyOverrides(instanceObj, overrides);
        }
        catch (const std::exception& e)
        {
            DEKI_LOG_ERROR("Scene::ExpandInstance: Failed to parse overrides: %s", e.what());
        }
    }

    // Reset resolution state on all expanded components so ProcessInternalAwake()
    // resolves AssetRefs (sprite textures, fonts, etc.) on the next frame.
    // This mirrors InvalidateAllAssets() which is what makes alt-tab fix rendering.
    VisitSubtree(instanceObj,
                 [](Object* obj)
                 {
                     for (auto* comp : obj->GetComponents())
                     {
                         comp->ResetRefsResolved();
                     }
                 });

    m_ComponentsCacheDirty = true;
    s_ExpandingGuids.erase(guid);
    return true;
}

void Scene::CollapseInstance(Object* instanceObj)
{
    if (!instanceObj)
    {
        return;
    }

    // Delete all children (they are expanded from source). Announced like any
    // other destruction: the editor's undo history held pointers into them.
    auto children = instanceObj->GetChildren();  // copy
    for (auto* child : children)
    {
#ifdef DEKI_EDITOR
        AnnounceSubtreeDestroy(this, child);
#endif
        instanceObj->RemoveChild(child);
        delete child;
    }

    m_ComponentsCacheDirty = true;
}

void Scene::ApplyOverrides(Object* instanceObj, const nlohmann::json& overrides)
{
    if (!overrides.is_array())
    {
        return;
    }

    auto& registry = ComponentRegistry::Instance();

    for (const auto& override : overrides)
    {
        std::string objectPath = override.value("objectPath", "");

        // Handle object-level property overrides (e.g., active state)
        if (override.contains("objectProperty"))
        {
            std::string objProp = override["objectProperty"].get<std::string>();
            Object* target = FindObjectByPath(instanceObj, objectPath);
            if (!target)
            {
                continue;
            }

            if (objProp == "active" && override.contains("value"))
            {
                target->SetActive(override["value"].get<bool>());
            }
            continue;
        }

        std::string componentType = override.value("component", "");
        std::string propertyName = override.value("property", "");

        if (componentType.empty() || propertyName.empty())
        {
            continue;
        }

        // Find target object
        Object* target = FindObjectByPath(instanceObj, objectPath);
        if (!target)
        {
            continue;
        }

        // Find component
        const ComponentMeta* meta = registry.GetMeta(componentType);
        if (!meta)
        {
            continue;
        }

        Component* comp = target->GetComponentByTypeId(meta->typeId);
        if (!comp)
        {
            continue;
        }

        // The property, on this class or any base, and its value.
        const PropertyInfo* prop = FindProperty(*meta, propertyName);
        if (prop && override.contains("value"))
        {
            PropertyFromJson(comp, *prop, override["value"]);
        }
    }
}

Object* Scene::FindObjectByPath(Object* root, const std::string& path)
{
    if (path.empty())
    {
        return root;
    }

    Object* current = root;
    size_t start = 0;

    while (start < path.size())
    {
        size_t end = path.find('/', start);
        std::string segment = (end == std::string::npos) ? path.substr(start) : path.substr(start, end - start);

        if (segment.empty())
        {
            start = (end == std::string::npos) ? path.size() : end + 1;
            continue;
        }

        Object* found = nullptr;
        for (auto* child : current->GetChildren())
        {
            if (child->GetName() == segment)
            {
                found = child;
                break;
            }
        }

        if (!found)
        {
            return nullptr;
        }
        current = found;
        start = (end == std::string::npos) ? path.size() : end + 1;
    }

    return current;
}

void Scene::CollectOverrides(const Object* instanceRoot, const Object* obj, nlohmann::json& overrides) const
{
    TryCollectOverrides(instanceRoot, obj, overrides);
}

bool Scene::TryCollectOverrides(const Object* instanceRoot, const Object* obj, nlohmann::json& overrides) const
{
    if (!instanceRoot->IsSceneInstance() || !s_GuidToPathResolver)
    {
        return false;
    }

    // Load source scene for comparison
    std::string sourcePath = s_GuidToPathResolver(instanceRoot->GetSourceSceneGuid());
    if (sourcePath.empty())
    {
        return false;
    }

    Scene sourceScene;
    if (!sourceScene.LoadFromFile(sourcePath))
    {
        return false;
    }

    auto& registry = ComponentRegistry::Instance();

    // Compare each child of the instance against the corresponding source object
    std::function<void(const Object*, const Object*)> diffObjects =
        [&](const Object* instanceObj, const Object* sourceObj)
    {
        if (!instanceObj || !sourceObj)
        {
            return;
        }

        std::string objectPath = BuildObjectPath(const_cast<Object*>(instanceObj), const_cast<Object*>(instanceRoot));

        // Compare components
        for (const auto* comp : instanceObj->GetComponents())
        {
            const ComponentMeta* meta = registry.GetMeta(comp->GetType());
            if (!meta)
            {
                continue;
            }

            // Find corresponding component in source
            const Component* sourceComp = sourceObj->GetComponentByTypeId(meta->typeId);
            if (!sourceComp)
            {
                continue;
            }

            // Compare each property, the base classes' too
            for (const PropertyInfo* propPtr : AllProperties(*meta))
            {
                const PropertyInfo& prop = *propPtr;

                // Skip ObjectRef properties - IDs are remapped per-instance
                // and cannot be meaningfully compared or stored as overrides
                if (prop.type == PropertyType::ObjectRef)
                {
                    continue;
                }
                if (prop.type == PropertyType::Array && prop.elementType == PropertyType::ObjectRef)
                {
                    continue;
                }

                // Serialize both values to JSON for comparison
                nlohmann::json currentJson, sourceJson;
                SavePropertyToJson(comp, prop, currentJson);
                sourceScene.SavePropertyToJson(sourceComp, prop, sourceJson);

                if (currentJson.contains(prop.name) && sourceJson.contains(prop.name) &&
                    currentJson[prop.name] != sourceJson[prop.name])
                {
                    nlohmann::json override;
                    override["objectPath"] = objectPath;
                    override["component"] = meta->serializedName;
                    override["property"] = prop.name;
                    override["value"] = currentJson[prop.name];
                    override["sourceValue"] = sourceJson[prop.name];
                    overrides.push_back(override);
                }
            }
        }

        // Compare object-level active state
        if (instanceObj->IsActive() != sourceObj->IsActive())
        {
            nlohmann::json override;
            override["objectPath"] = objectPath;
            override["objectProperty"] = "active";
            override["value"] = instanceObj->IsActive();
            override["sourceValue"] = sourceObj->IsActive();
            overrides.push_back(override);
        }

        // Recurse into children (match by index since names could be duplicated)
        const auto& instanceChildren = instanceObj->GetChildren();
        const auto& sourceChildren = sourceObj->GetChildren();
        size_t minChildren = std::min(instanceChildren.size(), sourceChildren.size());
        for (size_t i = 0; i < minChildren; ++i)
        {
            diffObjects(instanceChildren[i], sourceChildren[i]);
        }
    };

    // Diff instance's children against source objects
    // Single-root: compare against root's children (ExpandInstance skips root wrapper)
    const auto& instanceChildren = instanceRoot->GetChildren();
    const auto& sourceRoots = sourceScene.GetObjects();

    const std::vector<Object*>& sourceCompareList =
        (sourceRoots.size() == 1) ? sourceRoots[0]->GetChildren() : sourceRoots;

    size_t minCount = std::min(instanceChildren.size(), sourceCompareList.size());
    for (size_t i = 0; i < minCount; ++i)
    {
        diffObjects(instanceChildren[i], sourceCompareList[i]);
    }

    // Single-root: also diff instance root's components against source root's components
    // (ExpandInstance copies root components onto instance object)
    if (sourceRoots.size() == 1)
    {
        diffObjects(instanceRoot, sourceRoots[0]);
    }
    return true;
}

std::string Scene::BuildObjectPath(Object* obj, Object* instanceRoot)
{
    if (obj == instanceRoot)
    {
        return "";
    }

    std::string path;
    Object* current = obj;

    while (current && current != instanceRoot)
    {
        if (!path.empty())
        {
            path = current->GetName() + "/" + path;
        }
        else
        {
            path = current->GetName();
        }
        current = current->GetParent();
    }

    return path;
}

#endif  // DEKI_EDITOR

}  // namespace Deki
