#include "RefIndex.h"

#include <deki/Object.h>
#include <deki/Scene.h>
#include <deki/ThreadLocal.h>

#include <algorithm>

namespace Deki
{

namespace
{
DEKI_THREAD_LOCAL RefIndex* s_Current = nullptr;
}

RefIndex::RefIndex(const Scene* scene, Object* root)
    : m_Scene(scene),
      m_Root(root),
      m_Before(s_Current)
{
    s_Current = this;
}

RefIndex::~RefIndex()
{
    s_Current = m_Before;
}

RefIndex* RefIndex::Of(const Scene* scene)
{
    return s_Current && s_Current->m_Scene == scene ? s_Current : nullptr;
}

void RefIndex::Add(Object* object)
{
    if (!object || object->IsPendingDestroy())
    {
        return;
    }
    m_Entries.push_back({ object->GetId(), object });
    for (Object* child : object->GetChildren())
    {
        Add(child);
    }
}

void RefIndex::List()
{
    m_Entries.clear();
    if (m_Root)
    {
        Add(m_Root);
    }
    else
    {
        for (Object* object : m_Scene->GetObjects())
        {
            Add(object);
        }
    }
    // Stable: of two with one id, the first the walk meets stays the first
    std::stable_sort(m_Entries.begin(), m_Entries.end(), [](const Entry& a, const Entry& b) { return a.id < b.id; });
    m_Stamp = Object::s_StructureStamp;
}

bool RefIndex::Find(uint32_t id, Object*& outObject)
{
    // A single reference is found sooner by walking
    if (!m_Root && ++m_Asked < 3)
    {
        return false;
    }
    if (m_Stamp != Object::s_StructureStamp)
    {
        List();
    }
    const auto at = std::lower_bound(m_Entries.begin(), m_Entries.end(), id,
                                     [](const Entry& entry, uint32_t wanted) { return entry.id < wanted; });
    if (at == m_Entries.end() || at->id != id)
    {
        outObject = nullptr;
        return !m_Root;
    }
    // Destroying an object only marks it until the phase ends
    for (const Object* o = at->object; o; o = o->GetParent())
    {
        if (o->IsPendingDestroy())
        {
            return false;
        }
    }
    outObject = at->object;
    return true;
}

}  // namespace Deki
