#pragma once
#include <cstdint>

namespace Deki
{

class Scene;

/// The input system as the engine sees it, so it need not link to the
/// implementation in the input package DLL.
///
/// Coordinates are in world units (float); the implementation converts raw
/// device pixels before they reach colliders.
class IInputSystem
{
public:
    virtual ~IInputSystem() = default;

    virtual void Initialize() = 0;
    virtual void Shutdown() = 0;

    virtual void DispatchInput(Scene* scene, float x, float y, bool down, bool move, bool up) = 0;

    // Feeds a key press or release from the host, such as the editor's play
    // view forwarding keys, so game code polls keys as it would with a real
    // keyboard driver. Key codes follow InputKeys.h.
    virtual void DispatchKey(uint32_t key, bool down) = 0;

    // Feeds a pointer from the host in the game screen's pixels, such as the
    // editor's Play view forwarding the mouse, so game code hears it as an
    // input event and colliders get it, as with a touch on a device. Returns
    // false when this input system cannot; the host then calls DispatchInput.
    virtual bool DispatchPointer([[maybe_unused]] int32_t screenX, [[maybe_unused]] int32_t screenY,
                                 [[maybe_unused]] bool down, [[maybe_unused]] bool move, [[maybe_unused]] bool up)
    {
        return false;
    }

    virtual bool IsInitialized() const = 0;

    // Polls the input drivers. Engine::Update calls it once per frame.
    virtual void Update() = 0;

    // True when an input driver asked the application to quit (such as a
    // window close). Engine::RunMainLoop polls it.
    virtual bool ShouldExit() const = 0;

    // Feeds where a host's analog stick points (0 the left, 1 the right), such
    // as the editor's Play view forwarding a gamepad: x and y each from -1 to
    // 1, right and up positive. Game code reads it as DekiInput::GetStick.
    virtual void DispatchStick([[maybe_unused]] int stick, [[maybe_unused]] float x, [[maybe_unused]] float y) {}

    // Feeds text from the host as UTF-8, such as what is typed or pasted over
    // the editor's Play view. The game hears a key press per character.
    // `pasted` says it came from the clipboard, where it may have many lines.
    virtual void DispatchText([[maybe_unused]] const char* utf8, [[maybe_unused]] bool pasted) {}

    // True while something in the game, such as a focused text box, wants
    // text. The host then sends what the keyboard types with DispatchText,
    // and not the keys that typed it.
    virtual bool WantsText() const { return false; }
};

}  // namespace Deki
