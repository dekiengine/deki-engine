#pragma once

// Profiling macros for marking code paths:
//
//   void MyFunction() {
//       DEKI_PROFILE_SCOPE;  // this function, by its name
//       // ...
//   }
//
//   {
//       DEKI_PROFILE_SCOPE_C("rendering", "Shadows");  // a section, in a category
//       // ...
//   }
//
// In the editor (DEKI_EDITOR) a scope is an event in the Profiler's frame
// while it records, shown in its Timeline and Hierarchy where it ran; the
// rest of the time a scope costs one call that does nothing. In a game they
// expand to nothing.
//
// Categories colour the Profiler's bars: "rendering", "lifecycle",
// "components" (the default), "playmode", "editor". Names are kept as they
// are, so pass text that lives as long as the program: a literal, or a
// ComponentTypeInfo's name.

#ifdef DEKI_EDITOR

#include "deki/Export.h"

namespace Deki
{
namespace Profiling
{

/// Where scopes go: the editor's Profiler sets these while it records. Begin
/// says whether it took the scope; End is called only for those it took.
using BeginHook = bool (*)(const char* category, const char* name);
using EndHook = void (*)();

/// Both, or nullptr for both to stop.
DEKI_ENGINE_API void SetHooks(BeginHook begin, EndHook end);
DEKI_ENGINE_API bool BeginScope(const char* category, const char* name);
DEKI_ENGINE_API void EndScope();

/// A scope for as long as it lives.
class Scope
{
public:
    Scope(const char* category, const char* name)
        : m_Taken(BeginScope(category, name))
    {
    }
    ~Scope()
    {
        if (m_Taken)
        {
            EndScope();
        }
    }

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    bool m_Taken;
};

}  // namespace Profiling
}  // namespace Deki

#define DEKI_PROFILE_JOIN_(a, b) a##b
#define DEKI_PROFILE_JOIN(a, b) DEKI_PROFILE_JOIN_(a, b)
#define DEKI_PROFILE_SCOPE_C(category, name)                                                                           \
    ::Deki::Profiling::Scope DEKI_PROFILE_JOIN(dekiProfileScope, __LINE__)(category, name)

#else

#define DEKI_PROFILE_SCOPE_C(category, name)

#endif

#define DEKI_PROFILE_SCOPE_N(name) DEKI_PROFILE_SCOPE_C("components", name)
#define DEKI_PROFILE_SCOPE DEKI_PROFILE_SCOPE_N(__func__)

// Not recorded anywhere yet; kept so code marked with them builds.
#define DEKI_PROFILE_FRAME
#define DEKI_PROFILE_FRAME_N(name)
#define DEKI_PROFILE_PLOT(name, value)
#define DEKI_PROFILE_MESSAGE(text, size)
#define DEKI_PROFILE_SCOPE_COLOR(color)
