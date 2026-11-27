// The editor's side of the profiling macros (deki/profiling/Profiler.h): a
// game build compiles nothing from here.
#ifdef DEKI_EDITOR

#include "deki/profiling/Profiler.h"

#include <atomic>

namespace Deki
{
namespace Profiling
{

namespace
{
std::atomic<BeginHook> s_Begin{ nullptr };
std::atomic<EndHook> s_End{ nullptr };
}  // namespace

void SetHooks(BeginHook begin, EndHook end)
{
    // End first when stopping and last when starting, so a scope taken by
    // Begin always finds an End.
    if (begin && end)
    {
        s_End.store(end);
        s_Begin.store(begin);
    }
    else
    {
        s_Begin.store(nullptr);
        s_End.store(nullptr);
    }
}

bool BeginScope(const char* category, const char* name)
{
    const BeginHook begin = s_Begin.load(std::memory_order_relaxed);
    return begin && begin(category, name);
}

void EndScope()
{
    const EndHook end = s_End.load(std::memory_order_relaxed);
    if (end)
    {
        end();
    }
}

}  // namespace Profiling
}  // namespace Deki

#endif  // DEKI_EDITOR
