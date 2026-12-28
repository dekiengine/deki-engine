#pragma once

#include <cstdint>

namespace Deki
{

/// What a host's mouse does beside the pointer: its right and middle button
/// and its wheel. The editor's Play view sends them, the input package takes
/// them and tells the game. The pointer and the left button go through
/// IInputSystem::DispatchPointer.
///
/// Apart from IInputSystem, so an input package from before it still loads: it
/// sets no handler, and the host sends to nobody.
namespace HostMouse
{

enum class Button : uint8_t
{
    Right,
    Middle
};

/// Positions are in the game screen's pixels.
struct Handler
{
    void (*button)(Button button, int32_t screenX, int32_t screenY, bool down) = nullptr;
    /// `steps` is how far the wheel turned, positive up, away from the user.
    void (*wheel)(int32_t screenX, int32_t screenY, float steps) = nullptr;
};

/// Sets who takes them; an empty Handler for nobody. The one that set it takes
/// it back before its code is unloaded.
void SetHandler(const Handler& handler);

/// Who takes them. Either function can be nullptr.
const Handler& GetHandler();

}  // namespace HostMouse

}  // namespace Deki
