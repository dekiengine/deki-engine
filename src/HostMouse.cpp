#include <deki/HostMouse.h>

namespace Deki::HostMouse
{

namespace
{
Handler s_Handler;
}

void SetHandler(const Handler& handler)
{
    s_Handler = handler;
}

const Handler& GetHandler()
{
    return s_Handler;
}

}  // namespace Deki::HostMouse
