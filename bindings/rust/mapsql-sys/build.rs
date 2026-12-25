//! Links MapSQL: the shared library libmapsql, or with the `static` feature the static
//! libmapsql_core and the C++ standard library. MAPSQL_LIB_DIR is the directory that holds them
//! (MapSQL's build directory's src/).

fn main() {
    println!("cargo:rerun-if-env-changed=MAPSQL_LIB_DIR");
    let windows = std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("windows");
    let is_static = std::env::var_os("CARGO_FEATURE_STATIC").is_some();
    if let Ok(dir) = std::env::var("MAPSQL_LIB_DIR") {
        println!("cargo:rustc-link-search=native={dir}");
        // Linked into the program, so a new build of the library must link it again.
        if is_static {
            let file = if windows { "mapsql_core.lib" } else { "libmapsql_core.a" };
            println!("cargo:rerun-if-changed={dir}/{file}");
        }
    }
    if is_static {
        println!("cargo:rustc-link-lib=static=mapsql_core");
        match std::env::var("CARGO_CFG_TARGET_OS").as_deref() {
            Ok("macos") | Ok("ios") => println!("cargo:rustc-link-lib=dylib=c++"),
            Ok("windows") => {
                println!("cargo:rustc-link-lib=dylib=bcrypt");
                println!("cargo:rustc-link-lib=dylib=ws2_32");
            }
            _ => println!("cargo:rustc-link-lib=dylib=stdc++"),
        }
    } else {
        println!("cargo:rustc-link-lib=dylib=mapsql");
    }
}
