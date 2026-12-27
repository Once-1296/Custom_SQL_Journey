//! Links MapSQL. With MAPSQL_LIB_DIR set, the build of MapSQL in that directory (its build
//! directory's src/): the shared libmapsql, or with the `static` feature the static
//! libmapsql_core and the C++ standard library. Otherwise, with the `bundled` feature (the
//! default), MapSQL itself compiled from the amalgamation in amalgamation/ (or in
//! MAPSQL_AMALGAMATION_DIR), so that nothing needs to be installed first.

use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-env-changed=MAPSQL_LIB_DIR");
    println!("cargo:rerun-if-env-changed=MAPSQL_AMALGAMATION_DIR");
    match std::env::var("MAPSQL_LIB_DIR") {
        Ok(dir) => link_installed(&dir),
        Err(_) if std::env::var_os("CARGO_FEATURE_BUNDLED").is_some() => bundled::compile(),
        Err(_) => panic!(
            "mapsql-sys: set MAPSQL_LIB_DIR to the directory holding MapSQL's library, or turn \
             on the `bundled` feature to compile MapSQL into the crate"
        ),
    }
}

fn target_os() -> String {
    std::env::var("CARGO_CFG_TARGET_OS").unwrap_or_default()
}

fn link_installed(dir: &str) {
    println!("cargo:rustc-link-search=native={dir}");
    if std::env::var_os("CARGO_FEATURE_STATIC").is_none() {
        println!("cargo:rustc-link-lib=dylib=mapsql");
        return;
    }
    // Linked into the program, so a new build of the library must link it again.
    let file = if target_os() == "windows" {
        "mapsql_core.lib"
    } else {
        "libmapsql_core.a"
    };
    println!("cargo:rerun-if-changed={dir}/{file}");
    println!("cargo:rustc-link-lib=static=mapsql_core");
    match target_os().as_str() {
        "macos" | "ios" => println!("cargo:rustc-link-lib=dylib=c++"),
        "windows" => system_libraries(),
        _ => println!("cargo:rustc-link-lib=dylib=stdc++"),
    }
}

// Secure random bytes come from BCrypt, and sockets from Winsock.
fn system_libraries() {
    println!("cargo:rustc-link-lib=dylib=bcrypt");
    println!("cargo:rustc-link-lib=dylib=ws2_32");
}

#[cfg(feature = "bundled")]
mod bundled {
    use super::*;

    pub fn compile() {
        let dir = std::env::var_os("MAPSQL_AMALGAMATION_DIR")
            .map(PathBuf::from)
            .unwrap_or_else(|| {
                PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap()).join("amalgamation")
            });
        let source = dir.join("mapsql.cpp");
        if !source.is_file() {
            panic!(
                "mapsql-sys: {} isn't there. In a checkout of MapSQL, run \
                 tools/package/prepare.py rust first, or set MAPSQL_LIB_DIR to a build of MapSQL",
                source.display()
            );
        }
        println!("cargo:rerun-if-changed={}", source.display());
        if matches!(target_os().as_str(), "macos") {
            macos_deployment_target();
        }
        let mut build = cc::Build::new();
        build
            .cpp(true)
            .std("c++20")
            .file(&source)
            .include(&dir)
            .warnings(false);
        if build.get_compiler().is_like_msvc() {
            build
                .flag("/utf-8")
                .flag("/bigobj")
                .flag("/permissive-")
                .flag("/Zc:__cplusplus");
            build.flag("/EHsc").define("_CRT_SECURE_NO_WARNINGS", None);
        } else {
            build.flag("-fexceptions");
        }
        build.compile("mapsql_bundled");
        match target_os().as_str() {
            "windows" => system_libraries(),
            "linux" | "android" | "freebsd" | "netbsd" | "openbsd" => {
                println!("cargo:rustc-link-lib=dylib=pthread")
            }
            _ => {}
        }
    }

    // MapSQL prints floating-point numbers with std::to_chars, which Apple's C++ library has from
    // macOS 13.3 on; Rust's own default target is older, so cc would refuse to compile it.
    fn macos_deployment_target() {
        const OLDEST: (u32, u32) = (13, 3);
        let wanted = std::env::var("MACOSX_DEPLOYMENT_TARGET").ok();
        let version = wanted.as_deref().map(|text| {
            let mut parts = text.split('.').map(|part| part.parse::<u32>().unwrap_or(0));
            (parts.next().unwrap_or(0), parts.next().unwrap_or(0))
        });
        if version.is_none_or(|version| version < OLDEST) {
            if let Some(text) = wanted {
                println!("cargo:warning=MapSQL needs macOS 13.3 or later, not {text}: compiling it for 13.3");
            }
            // cc reads the variable from the build script's own environment.
            std::env::set_var("MACOSX_DEPLOYMENT_TARGET", "13.3");
        }
    }
}

#[cfg(not(feature = "bundled"))]
mod bundled {
    pub fn compile() {
        unreachable!("only called with the bundled feature")
    }
}
