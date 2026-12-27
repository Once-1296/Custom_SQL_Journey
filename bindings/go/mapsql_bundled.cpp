// clang-format off: Go reads the build constraint below only as written
//go:build !mapsql_shared && !mapsql_static

// Without a build tag, MapSQL is compiled into the Go program from the amalgamation, which the
// module carries from its release tags on (in a checkout, tools/package/prepare.py writes it).
// This file only says so when it is missing.

#if !__has_include("mapsql_amalgamation.cpp")
#error "MapSQL's amalgamation (bindings/go/mapsql_amalgamation.cpp) isn't there: run tools/package/prepare.py go, or build with -tags mapsql_shared or mapsql_static to link a build of MapSQL"
#endif
