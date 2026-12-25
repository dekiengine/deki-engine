#pragma once

// Finds objects by id quickly while many ObjectRefs are resolved together.
//
// Scene::FindDekiObject(id) walks the scene until it meets the object. A page
// or a spawned scene resolves one reference after another, and each of them
// walked the whole scene: 20 ms for one row of a list on an ESP32-P4. While a
// RefIndex is alive, its scene looks the ids up in a sorted list instead.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Deki
{

class Object;
class Scene;

class RefIndex
{
public:
    /// Of the whole `scene`, or of the objects under `root` alone: the
    /// references of what was just spawned stay in it, and the scene is walked
    /// for one that does not.
    explicit RefIndex(const Scene* scene, Object* root = nullptr);
    ~RefIndex();
    RefIndex(const RefIndex&) = delete;
    RefIndex& operator=(const RefIndex&) = delete;

    /// The one that serves `scene` now, or nullptr.
    static RefIndex* Of(const Scene* scene);

    /// The first live object with that id, as FindDekiObject has it; false
    /// when the scene has to be walked for it.
    bool Find(uint32_t id, Object*& outObject);

private:
    struct Entry
    {
        uint32_t id;
        Object* object;
    };
    void List();
    void Add(Object* object);

    const Scene* m_Scene;
    Object* m_Root;
    RefIndex* m_Before;
    std::vector<Entry> m_Entries;
    // Of which structure the list is; 0 before there is one
    uint32_t m_Stamp = 0;
    uint32_t m_Asked = 0;
};

}  // namespace Deki
