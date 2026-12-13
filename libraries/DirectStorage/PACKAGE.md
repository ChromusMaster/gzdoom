# DirectStorage SDK (vendored, not yet used)

- Source: Microsoft.Direct3D.DirectStorage 1.4.0-preview1-2603.504 (NuGet package, provided locally).
- Contents here: headers (`include/`) and the x64 import library (`lib/x64/`).
- Not included: `dstorage.dll` and `dstoragecore.dll` (runtime binaries, under `LICENSE.txt` of the package). Copy them from the package when the feature is wired up.
- Not wired into CMake or the code yet. Nothing in `src/` includes these headers.
- Preview notes from upstream: staging buffers above 256 MB may fail on some GPUs; Zstd GPU fallback may TDR.
- License for the headers: `LICENSE-CODE.txt` (MIT).
