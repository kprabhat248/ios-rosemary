use std::path::PathBuf;

const CLANG: &str = "/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang";
const SYSROOT: &str = "/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX26.5.sdk";

fn main() {
    let mesa = std::path::absolute("../bifrost/mesa").unwrap();
    let build = mesa.join("build");
    let out = PathBuf::from(std::env::var("OUT_DIR").unwrap());

    // NIR ABI: the shim must compile with Mesa's own -D set. The one that
    // matters is HAVE_FUNC_ATTRIBUTE_PACKED => nir_instr_type is a packed
    // (1-byte) enum => sizeof(nir_instr) = 32. Anything else mismatches the
    // libs by 8 bytes and every read through nir.h lands shifted.
    let defs_src = std::fs::read_to_string("shim/mesa-defs.txt")
        .expect("shim/mesa-defs.txt missing");

    let mut cc = std::process::Command::new(CLANG);
    cc.args([
        "-g", "-c", "-fPIC",
        &format!("-isysroot{SYSROOT}"),
        "shim/nirrt.c",
        "-o",
    ]);
    let obj = out.join("nirrt.o");
    cc.arg(&obj);
    for d in defs_src.lines() {
        let d = d.trim();
        if d.starts_with("-D") {
            cc.arg(d);
        }
    }
    for e in [
        "HAVE_PTHREAD",
        "HAVE_STRUCT_TIMESPEC",
        "HAVE_TIMESPEC_GET",
        "HAVE_CLOCK_GETTIME",
    ] {
        cc.arg(format!("-D{e}"));
    }
    for (base, rel) in [
        ("build", "src/compiler/nir"),
        ("build", "src/compiler"),
        ("build", "src/util"),
        ("build", "include/gallium"),
        ("mesa", "src"),
        ("mesa", "src/compiler"),
        ("mesa", "src/compiler/nir"),
        ("mesa", "src/util"),
        ("mesa", "src/util/format"),
        ("mesa", "include"),
        ("build", "src"),
        ("mesa", "src/gallium/include"),
        ("mesa", "src/panfrost"),
        ("mesa", "src/panfrost/include"),
        ("build", "src/panfrost"),
        ("build", "src/panfrost/genxml"),
        ("mesa", "include/drm-uapi"),
    ] {
        let dir = match base {
            "build" => &build,
            _ => &mesa,
        };
        cc.arg(format!("-I{}/{}", dir.display(), rel));
    }
    let st = cc.status().expect("clang");
    assert!(st.success(), "compiling shim/nirrt.c failed");

    // Mesa static libs — EXACT order from harness/build-nirfbasic.sh.
    let mut link: Vec<String> = vec![obj.display().to_string()];
    let libs = [
        "src/panfrost/compiler/bifrost/libpanfrost_bifrost.a",
        "src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a",
        "src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a",
        "src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a",
        "src/panfrost/compiler/midgard/libpanfrost_midgard.a",
        "src/panfrost/compiler/libpanfrost_compiler.a",
        "src/compiler/nir/libnir.a",
        "src/compiler/libcompiler.a",
        "src/compiler/spirv/libvtn.a",
        "src/util/libmesa_util.a",
        "src/util/libmesa_util_simd.a",
        "src/util/blake3/libblake3.a",
        "src/c11/impl/libmesa_util_c11.a",
        "src/panfrost/model/libpanfrost_model_lib.a",
        "src/panfrost/shared/libpanfrost_shared.a",
        "src/panfrost/lib/libpanfrost_lib.a",
        "src/panfrost/genxml/libpanfrost_decode.a",
    ];
    for l in libs {
        link.push(format!("{}/build/{}", mesa.display(), l));
    }
    for v in ["4", "5", "6", "7", "9", "10", "11", "12", "13", "14"] {
        link.push(format!(
            "{}/build/src/panfrost/lib/libpan-arch-v{}.a",
            mesa.display(),
            v
        ));
    }
    for v in ["5", "6", "7", "9", "10", "11", "12", "13", "14"] {
        link.push(format!(
            "{}/build/src/panfrost/lib/libpan-format-v{}.a",
            mesa.display(),
            v
        ));
    }
    for l in &link {
        println!("cargo:rustc-link-arg-bins={l}");
    }
    println!("cargo:rustc-link-arg-bins=-lz");
    // keep the linker off CommandLineTools' broken 27.0 tapi files
    println!("cargo:rustc-link-arg-bins=-isysroot{SYSROOT}");
}
