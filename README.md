# gen_importlib

Generate a Windows x64 DLL export definition (`.def`) and a MinGW import library (`.dll.a`) from AMD64 COFF object files and static archives. Both outputs come from the same symbol scan. You can generate them before the target DLL exists.

## Build and run the CLI

From an MSYS2 UCRT64 shell in the repository directory, build the CLI with a C++20 compiler.

```sh
g++ -std=c++20 -O2 -municode gen_importlib.cpp -o gen_importlib.exe
```

```text
gen_importlib.exe NM DLLTOOL DLL_BASENAME OUTPUT.def OUTPUT.dll.a INPUT [INPUT ...]
```

The first two arguments preserve the calling convention of the original build script. Pass the literals `nm dlltool` or keep your existing tool paths. The CLI generates both files in-process. Supply a printable ASCII DLL basename and at least one input. The output directories must already exist. Success is silent and returns exit code zero. Errors go to stderr and return a nonzero exit code.

### Example

Save the following two definitions in `demo.c`.

```c
int demo_value = 7;
int demo_add(int x) { return x + demo_value; }
```

```sh
gcc -c demo.c -o demo.o
./gen_importlib.exe nm dlltool demo.dll demo.def libdemo.dll.a demo.o
gcc -shared demo.o demo.def -Wl,--exclude-all-symbols -o demo.dll
```

`demo.def` lists `demo_add` as a function and marks `demo_value` as `DATA`. Link client code against `libdemo.dll.a` and place `demo.dll` beside the client executable at runtime. To scan several inputs, append their paths to the same CLI invocation.

## Embed in C++

Copy `gen_importlib.hh` into your project. Define `GEN_IMPORTLIB_IMPLEMENTATION` before the first include in exactly one C++20 source file. Every other source file can include the header normally.

```cpp
#define GEN_IMPORTLIB_IMPLEMENTATION
#include "gen_importlib.hh"

int main() {
    std::size_t count = 0;
    return gen_importlib("demo.o", "demo.dll", "libdemo.dll.a", "demo.def", &count)
        ? 0 : 1;
}
```

The C++ argument order is **input, DLL basename, import library, DEF**. For multiple inputs, pass a braced list such as `{"libcore.a", "extra.o"}` or a `std::span<const std::filesystem::path>`. The function returns `true` once both outputs are published. The optional count receives the number of distinct exports on success and zero on failure.

## Build the generator as a DLL

```sh
g++ -std=c++20 -O2 -DGEN_IMPORTLIB_BUILD_DLL -shared gen_importlib.cpp \
    -Wl,--out-implib,libgen_importlib.dll.a -o gen_importlib.dll
```

In this mode, include `gen_importlib.hh` for its declarations, link the caller with `-L. -lgen_importlib`, and deploy `gen_importlib.dll` alongside it. The DLL exposes a C++ interface, so build the caller with a compatible UCRT64 C++ toolchain.

## Inputs and exports

- Inputs can be native AMD64 COFF objects (including BigObj), regular archives, or GNU thin archives with their referenced members available. Existing import libraries and LTO or LLVM bitcode objects are unsupported.
- Export names keep their original spelling. For duplicate names, the first definition encountered determines the import kind. The order of entries in the DEF is unspecified.
- The generator skips undefined references, section labels, and selected compiler and C++ library symbols. Ordinary data definitions and COMMON symbols receive the `DATA` marker.

For builds that use the older `archive2implib` CLI, compile `gen_importlib.cpp` with `-DGEN_IMPORTLIB_LEGACY_CLI -municode`. Its argument order is `INPUT [INPUT ...] DLL_BASENAME OUTPUT.dll.a OUTPUT.def`.
