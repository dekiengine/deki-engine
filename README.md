<picture>
  <source media="(prefers-color-scheme: light)" srcset="docs/brand/deki-engine-logo-horizontal-on-light.svg">
  <img alt="Deki Engine" src="docs/brand/deki-engine-logo-horizontal-on-dark.svg" width="420">
</picture>

# Deki Engine

The core of [Deki](https://dekiengine.com), a modular C++ engine for apps and
games in 2D and 3D. Made first for small devices like the ESP32 and handhelds,
and it runs on the desktop and in a web browser too.

This repository is only the part every project shares: objects and components,
scenes, assets, memory, and the interfaces that packages implement. Drawing,
input, sound and every board are [packages](https://dekiengine.com/packages/),
so a project takes only what it needs.

**[Download the editor](https://dekiengine.com/engine/#download)** ·
[Getting started](https://dekiengine.github.io/docs/guide-getting-started.html) ·
[Docs](https://dekiengine.github.io/docs/) ·
[Changelog](https://dekiengine.com/changelog/)

## A component

```cpp
#include <deki/Engine.h>

DEKI_CATEGORY("Game")
DEKI_DESCRIPTION("Moves the player.")
class Player : public Deki::Component
{
public:
    DEKI_EXPORT DEKI_RANGE(0, 20)
    float speed = 4.0f;

    void Update() override;
};
```

That is all of it: the editor lists `Player`, shows `speed` in the Inspector and
saves it in the scene. There is nothing to register.
[More on components](https://dekiengine.github.io/docs/guide-components.html).

## Build it

To make something with Deki, download the editor: the compiler is inside.

To work on the engine itself, clone
[deki-editor](https://github.com/dekiengine/deki-editor) with
`--recurse-submodules` and follow its
[SETUP.md](https://github.com/dekiengine/deki-editor/blob/master/SETUP.md). This
repository is its `deki-engine/` folder, and the engine's tests are in its
`tests/`. It needs GCC 16, for C++26 reflection.

| Folder | What |
| --- | --- |
| `include/deki/` | The public headers, in `namespace Deki` |
| `include/deki/providers/` | The interfaces packages implement: display, input, files, memory, time, power |
| `src/` | The implementation |
| `tools/` | The reflection code generator |

Buffers in code that runs on a device come from `Deki::Memory`, never from
`new[]` or `malloc`: [why, and how](https://dekiengine.github.io/docs/guide-memory.html).

## Status

0.x: file formats can still change before 1.0, and every breaking change comes
with a way to migrate. See
[COMPATIBILITY.md](https://github.com/dekiengine/deki-editor/blob/master/COMPATIBILITY.md).

## Contributing and licence

[CONTRIBUTING.md](https://github.com/dekiengine/deki-editor/blob/master/CONTRIBUTING.md)
and [SECURITY.md](https://github.com/dekiengine/deki-editor/blob/master/SECURITY.md)
are in the editor's repository. Written and maintained by **Kirbyrawr**, with
early engine work by **@imanol**.

[Apache License 2.0](LICENSE). Bundled third-party code is listed in
[NOTICE](NOTICE).
