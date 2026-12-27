# The addon as npm builds it (node-gyp), when no prebuilt one fits: src/addon.c with MapSQL
# compiled in from the amalgamation (tools/package/prepare.py puts it in amalgamation/).
# MapSQL's own build makes the same addon with CMake (CMakeLists.txt).
{
  "targets": [
    {
      "target_name": "mapsql",
      "sources": ["src/addon.c", "amalgamation/mapsql.cpp"],
      "include_dirs": ["amalgamation"],
      "cflags_cc!": ["-fno-exceptions", "-std=gnu++17", "-std=gnu++20"],
      "cflags_cc": ["-std=c++20", "-fexceptions"],
      "cflags_c": ["-std=c11"],
      "xcode_settings": {
        "CLANG_CXX_LANGUAGE_STANDARD": "c++20",
        "GCC_ENABLE_CPP_EXCEPTIONS": "YES",
        "MACOSX_DEPLOYMENT_TARGET": "14.0"
      },
      "msvs_settings": {
        "VCCLCompilerTool": {
          "ExceptionHandling": 1,
          "AdditionalOptions": ["/std:c++20", "/utf-8", "/bigobj", "/permissive-",
                                "/Zc:__cplusplus"]
        }
      },
      "conditions": [
        ["OS=='win'", {
          "defines": ["_CRT_SECURE_NO_WARNINGS"],
          "libraries": ["bcrypt.lib", "ws2_32.lib"]
        }],
        ["OS=='linux'", {
          "libraries": ["-pthread"]
        }]
      ]
    }
  ]
}
