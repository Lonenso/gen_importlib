// Build the default CLI with MSYS2 UCRT64:
//   g++ -std=c++20 -O2 -municode gen_importlib.cpp -o gen_importlib.exe
// To build a DLL and its import library:
//   g++ -std=c++20 -O2 -DGEN_IMPORTLIB_BUILD_DLL -shared gen_importlib.cpp -Wl,--out-implib,libgen_importlib.dll.a -o gen_importlib.dll
// To embed the library in an application, see gen_importlib.hh.
#define GEN_IMPORTLIB_IMPLEMENTATION
#include "gen_importlib.hh"

#ifndef GEN_IMPORTLIB_BUILD_DLL
#include <iostream>
#include <string>
#include <vector>
#ifdef GEN_IMPORTLIB_LEGACY_CLI
#include <chrono>
#endif

int wmain(int argc, wchar_t **argv) {
#ifdef GEN_IMPORTLIB_LEGACY_CLI
    // Compile with -DGEN_IMPORTLIB_LEGACY_CLI -municode for the archive2implib interface.
    const bool benchmark = argc > 1 && std::wstring_view(argv[1]) == L"--benchmark";
    const int first_input = benchmark ? 2 : 1;
    if (argc - first_input < 4) {
        std::cerr << "Usage: archive2implib [--benchmark] INPUT [INPUT ...] DLL_BASENAME OUTPUT.dll.a OUTPUT.def\n";
        return 2;
    }
    const int end_input = argc - 3;
    const std::wstring_view dll_arg(argv[argc - 3]);
    const std::filesystem::path implib_path(argv[argc - 2]), def_path(argv[argc - 1]);
#else
    constexpr char usage[] =
        "Usage: gen_importlib NM DLLTOOL DLL_BASENAME OUTPUT.def OUTPUT.dll.a INPUT [INPUT ...]\n"
        "NM and DLLTOOL are placeholders for compatibility with the original build script.\n";
    if (argc == 2 && std::wstring_view(argv[1]) == L"--help") {
        std::cout << usage;
        return 0;
    }
    if (argc < 7) {
        std::cerr << usage;
        return 2;
    }
    const int first_input = 6, end_input = argc;
    const std::wstring_view dll_arg(argv[3]);
    const std::filesystem::path def_path(argv[4]), implib_path(argv[5]);
#endif

    std::string dll_name;
    for (wchar_t c : dll_arg) {
        if (c > 127) {
            std::cerr << "Expected an ASCII DLL basename.\n";
            return 2;
        }
        dll_name.push_back(static_cast<char>(c));
    }
    const std::vector<std::filesystem::path> inputs(argv + first_input, argv + end_input);
#ifdef GEN_IMPORTLIB_LEGACY_CLI
    std::size_t count;
    if (benchmark) {
        std::string line;
        while (std::getline(std::cin, line)) {
            const auto start = std::chrono::steady_clock::now();
            if (!gen_importlib(inputs, dll_name, implib_path, def_path, &count)) return 1;
            const auto elapsed = std::chrono::steady_clock::now() - start;
            std::cout << count << ' ' << std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()
                      << std::endl;
        }
        return 0;
    }
    if (!gen_importlib(inputs, dll_name, implib_path, def_path, &count)) return 1;
    std::cout << count << " exports\n";
    return 0;
#else
    return gen_importlib(inputs, dll_name, implib_path, def_path) ? 0 : 1;
#endif
}
#endif // GEN_IMPORTLIB_BUILD_DLL
