# Compiler settings shared by every MapSQL target.
#
# MapSQL uses LLVM-style RTTI (Kind tags + classof behind isa/cast/dyn_cast) instead of
# C++ RTTI, so everything, GoogleTest included, is built without RTTI. Mixing RTTI and
# no-RTTI object files can fail to link with "undefined reference to typeinfo for ...".

function(mapsql_disable_rtti target)
    if(MSVC)
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/GR->)
    else()
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
    endif()
endfunction()

function(mapsql_configure_target target)
    mapsql_disable_rtti(${target})

    if(MSVC)
        # /Zc:preprocessor: the conforming preprocessor, which reads raw string literals in macro
        # arguments (EXPECT_EQ(x, R"(...)")) correctly.
        target_compile_options(${target} PRIVATE
            /W4 /permissive- /utf-8 /Zc:preprocessor $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>)
        # Allow portable C functions such as std::getenv without MSVC's "unsafe" deprecations.
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        if(MAPSQL_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        # The last three are C++ only (the C API's tests are C).
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic
            -Wshadow -Wconversion -Wsign-conversion
            $<$<COMPILE_LANGUAGE:CXX>:-Wnon-virtual-dtor -Wold-style-cast -Woverloaded-virtual>)
        if(MAPSQL_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()

    if(MAPSQL_BUILD_FUZZERS)
        # Coverage instrumentation, so libFuzzer can steer toward unexplored code.
        target_compile_options(${target} PRIVATE -fsanitize=fuzzer-no-link)
    endif()

    if(MAPSQL_SANITIZERS)
        if(MSVC)
            message(FATAL_ERROR "MAPSQL_SANITIZERS is only supported with GCC and Clang")
        endif()
        list(JOIN MAPSQL_SANITIZERS "," sanitizers)
        target_compile_options(${target} PRIVATE
            -fsanitize=${sanitizers} -fno-sanitize-recover=all -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=${sanitizers})
    endif()
endfunction()
