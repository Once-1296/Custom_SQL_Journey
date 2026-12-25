//! Links MapSQL: the shared library libmapsql, or with the `static` feature the static
//! libmapsql_core and the C++ standard library. MAPSQL_LIB_DIR is the directory that holds them
//! (MapSQL's build directory's src/).

fn main() {
    println!("cargo:rerun-if-env-changed=MAPSQL_LIB_DIR");
    if let Ok(dir) = std::env::var("MAPSQL_LIB_DIR") {
        println!("cargo:rustc-link-search=native={dir}");
    }
    if std::env::var_os("CARGO_FEATURE_STATIC").is_some() {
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
