# SkyPack Extractor

SkyPack Extractor is a native Windows C++20 application for organizing
Minecraft 1.8.9 OptiFine and MCPatcher custom skies. It scans ZIP archives and
unzipped resource packs, extracts every sky layer and its properties, and
writes a searchable JSON/CSV catalog.

## Run

Launch the already-built application:

~~~powershell
.\build\bin\SkyPackExtractor.exe
~~~

You can also use the launcher, which builds the app first when needed:

~~~powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\run.ps1
~~~

The executable is native and does not require Node.js, Electron, Zig, or Visual
Studio at runtime.

## Supported packs

- ZIP resource packs
- Unzipped pack folders
- ZIPs containing one nested root folder
- assets/minecraft/mcpatcher/sky/world*/sky*.properties
- assets/minecraft/optifine/sky/world*/sky*.properties
- terrain/sky*/sky*.properties

Texture sources support neighboring defaults, ./, ~/, namespaced paths,
pack-root paths, and standard assets/minecraft paths.

## Output

~~~text
sky-library/
  catalog.json
  catalog.csv
  packs/
    <pack-slug>_<pack-hash>/
      pack.json
      layers/
        <world>/<layer>/
          settings.properties
          settings.json
          <sky-image>
~~~

Pack and image SHA-256 hashes are incremental. Matching image hashes are linked
as duplicates in JSON, CSV, and the desktop preview.

## Performance

- Scanning and extraction run on a dedicated worker thread.
- Folder hashing and copying use fixed 1 MiB buffers.
- ZIP images stream directly from decompression into the output file and hash.
- Packs are processed one at a time to keep memory bounded.
- Progress and results enter a thread-safe queue.
- The window drains at most 24 queued updates per message.
- Cancellation is checked during discovery and between every I/O chunk.
- The visible log is capped and trimmed in batches.

This keeps the native UI responsive while processing hundreds of packs.

## Build

The included build script uses the project-local Zig 0.16.0 compiler:

~~~powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
~~~

On a fresh checkout, bootstrap the checksum-pinned compiler first:

~~~powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\bootstrap-tools.ps1
~~~

A standard CMake build is also supported with Visual Studio or another Windows
C++20 toolchain.

## Test

~~~powershell
.\build\bin\sky_extractor_tests.exe
.\build\bin\SkyPackExtractor.exe --smoke-test
~~~

The native tests cover property parsing, all source forms, all supported sky
layouts, folder extraction, ZIP extraction, nested ZIP roots, CSV escaping,
duplicate image linking, JSON-safe legacy bytes, and cancellation.

Reference formats:

- [OptiFine custom sky documentation](https://github.com/sp614x/optifine/blob/master/OptiFineDoc/doc/sky.properties)
- [MCPatcher Better Skies documentation](https://github.com/pclewis/mcpatcher/blob/master/doc/sky.properties)
