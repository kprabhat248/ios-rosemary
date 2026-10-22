// air2nir v1: AIR bitcode -> Mesa NIR via the nirrt C facade -> Bifrost ISA.
//
// v1 scope: compute kernels — scalar f32 ops on a device float buffer (the
// tri.metal ck_main shape: zext/gep/load/fmul/fadd/store). Params are mapped
// to runtime sysvals until the descriptor layer exists: i32 kernel params
// become thread_position_in_grid.x, buffer args contribute a base of 0.
// vs/fs stages are v2 (panvk-style var/IO lowering).
//
// SSA is keyed by LLVMValueRef pointer identity: AIR bitcode values are
// unnamed, so textual names are not reliable keys.

use llvm_sys::bit_reader::LLVMParseBitcodeInContext2;
use llvm_sys::core::*;
use llvm_sys::prelude::*;
use std::collections::HashMap;
use std::ffi::{c_char, CStr, CString};
use std::os::raw::{c_int, c_uint};

// nirrt.o is added by build.rs via cargo:rustc-link-arg-bins; no #[link]
// attr here (there is no libnirrt.a in a search path).
extern "C" {
    fn nirrt_shader_new(arch: c_uint, stage: c_int) -> *mut c_char;
    fn nirrt_sysval_global_id_x(s: *mut c_char) -> NirDef;
    fn nirrt_ishl_imm_u32(s: *mut c_char, v: NirDef, shift: c_uint) -> NirDef;
    fn nirrt_imm_f32(s: *mut c_char, x: f32) -> NirDef;
    fn nirrt_load_global_f32(s: *mut c_char, addr: NirDef) -> NirDef;
    fn nirrt_fmul_f32(s: *mut c_char, a: NirDef, b: NirDef) -> NirDef;
    fn nirrt_fadd_f32(s: *mut c_char, a: NirDef, b: NirDef) -> NirDef;
    fn nirrt_store_global_f32(s: *mut c_char, val: NirDef, addr: NirDef);
    fn nirrt_compile(
        s: *mut c_char,
        arch: c_uint,
        gpu_id: c_uint,
        disasm_path: *const c_char,
        isa: *mut *mut c_char,
        isa_size: *mut usize,
    ) -> c_int;
    fn nirrt_isa_free(isa: *mut c_char);
}

/// nirrt_def is `struct nir_def *` — opaque; we only pass handles through.
#[repr(transparent)]
#[derive(Clone, Copy, PartialEq)]
struct NirDef(*mut c_char);

const G76_ARCH: c_uint = 7;
const G76_GPU_ID: c_uint = 0x72111000;
const MESA_SHADER_KERNEL: c_int = 7;

use llvm_sys::LLVMOpcode::*;

#[derive(Clone, Copy)]
enum Val {
    F32(NirDef),     // an f32 SSA value
    I32(NirDef),     // a u32 SSA value (gid for now)
    AddrGid(NirDef), // element address on a device float buffer, gid-indexed
}

struct Emitter {
    sh: *mut c_char,
    vals: HashMap<usize, Val>,
}

impl Emitter {
    unsafe fn key(v: LLVMValueRef) -> usize {
        v as usize
    }

    /// Resolve an f32 operand: an F32 SSA value, or an f32 constant.
    unsafe fn f32(&mut self, op: LLVMValueRef, tag: &str) -> Option<NirDef> {
        if LLVMIsConstant(op) == 1 {
            let c = const_f32(op)?;
            Some(nirrt_imm_f32(self.sh, c))
        } else {
            match self.vals.get(&Self::key(op)) {
                Some(Val::F32(d)) => Some(*d),
                _ => {
                    eprintln!("   ! operand {:?} on {} not yet mapped", llvm_desc(op), tag);
                    None
                }
            }
        }
    }

    unsafe fn emit(&mut self, ins: LLVMValueRef) {
        let dest = Self::key(ins);
        match LLVMGetInstructionOpcode(ins) {
            LLVMZExt => {
                // zext i32 gid -> i64: our address math stays in u32; carry it
                let src = self
                    .vals
                    .get(&Self::key(LLVMGetOperand(ins, 0)))
                    .and_then(|v| match v {
                        Val::I32(d) => Some(*d),
                        _ => None,
                    });
                match src {
                    Some(d) => {
                        self.vals.insert(dest, Val::I32(d));
                    }
                    None => eprintln!("   ! zext src not an i32 gid (v1 scope)"),
                }
            }
            LLVMGetElementPtr => {
                // gep float, ptr %buf, i64 %gid -> element address is the gid
                let idx = self.vals.get(&Self::key(LLVMGetOperand(ins, 1))).copied();
                match idx {
                    Some(Val::I32(gid)) => {
                        self.vals.insert(dest, Val::AddrGid(gid));
                    }
                    _ => eprintln!("   ! gep index not gid (v1 scope)"),
                }
            }
            LLVMLoad => {
                let ptr = self.vals.get(&Self::key(LLVMGetOperand(ins, 0))).copied();
                if let Some(Val::AddrGid(gid)) = ptr {
                    let addr = nirrt_ishl_imm_u32(self.sh, gid, 2); // float elems
                    let v = nirrt_load_global_f32(self.sh, addr);
                    self.vals.insert(dest, Val::F32(v));
                } else {
                    eprintln!("   ! load from unsupported ptr (v1 scope)");
                }
            }
            LLVMStore => {
                let val = self.f32(LLVMGetOperand(ins, 0), "store");
                let ptr = self.vals.get(&Self::key(LLVMGetOperand(ins, 1))).copied();
                if let (Some(val), Some(Val::AddrGid(gid))) = (val, ptr) {
                    let addr = nirrt_ishl_imm_u32(self.sh, gid, 2);
                    nirrt_store_global_f32(self.sh, val, addr);
                } else {
                    eprintln!("   ! store left unmapped (v1 scope)");
                }
            }
            LLVMFMul | LLVMFAdd => {
                let a = self.f32(LLVMGetOperand(ins, 0), "arith");
                let b = self.f32(LLVMGetOperand(ins, 1), "arith");
                if let (Some(a), Some(b)) = (a, b) {
                    let v = if LLVMGetInstructionOpcode(ins) == LLVMFMul {
                        nirrt_fmul_f32(self.sh, a, b)
                    } else {
                        nirrt_fadd_f32(self.sh, a, b)
                    };
                    self.vals.insert(dest, Val::F32(v));
                }
            }
            LLVMRet => {} // kernel body end; compile() follows
            _ => eprintln!("   ! unhandled {:?}", llvm_desc(ins)),
        }
    }
}

/// Scalar f32 constant printed by LLVM ("float 2.000000e+00").
unsafe fn const_f32(v: LLVMValueRef) -> Option<f32> {
    if LLVMIsConstant(v) != 1 {
        return None;
    }
    let p = LLVMPrintValueToString(v);
    let s = CStr::from_ptr(p).to_string_lossy().into_owned();
    LLVMDisposeMessage(p);
    let s = s.split_whitespace().last()?;
    s.parse::<f64>().ok().map(|d| d as f32)
}

/// Function name (AIR functions are named; only SSA values aren't).
unsafe fn fn_name(f: LLVMValueRef) -> String {
    CStr::from_ptr(LLVMGetValueName(f)).to_string_lossy().into_owned()
}

/// Short description for diagnostics (name or printed form).
unsafe fn llvm_desc(v: LLVMValueRef) -> String {
    let p = LLVMPrintValueToString(v);
    let s = CStr::from_ptr(p).to_string_lossy().into_owned();
    LLVMDisposeMessage(p);
    if s.len() > 60 {
        format!("{}…", &s[..60])
    } else {
        s
    }
}

fn main() {
    let path = std::env::args().nth(1).expect("usage: air2nir <file.air> [out.bin]");
    let cpath = CString::new(path).unwrap();
    unsafe {
        let ctx = LLVMContextCreate();
        let mut mem: LLVMMemoryBufferRef = std::ptr::null_mut();
        let mut ebuf: *mut c_char = std::ptr::null_mut();
        LLVMCreateMemoryBufferWithContentsOfFile(cpath.as_ptr(), &mut mem, &mut ebuf);
        if mem.is_null() {
            eprintln!(
                "open failed: {}",
                if ebuf.is_null() {
                    "<no message>".to_string()
                } else {
                    CStr::from_ptr(ebuf).to_string_lossy().into_owned()
                }
            );
            std::process::exit(1);
        }
        let mut module: LLVMModuleRef = std::ptr::null_mut();
        if LLVMParseBitcodeInContext2(ctx, mem, &mut module) != 0 {
            eprintln!("bitcode parse failed");
            std::process::exit(1);
        }
        let mut mlen: usize = 0;
        let mname =
            CStr::from_ptr(LLVMGetModuleIdentifier(module, &mut mlen))
                .to_string_lossy()
                .into_owned();
        println!("-- air2nir v1 | {}", mname);

        let mut f = LLVMGetFirstFunction(module);
        while !f.is_null() {
            let next = LLVMGetNextFunction(f); // grab first: emit may not touch f
            let fname = fn_name(f);
            if fname.starts_with("ck_") {
                println!("[kernel] {}", fname);

                let sh = nirrt_shader_new(G76_ARCH, MESA_SHADER_KERNEL);
                let mut em = Emitter {
                    sh,
                    vals: HashMap::new(),
                };

                // Param map (v1): i32 params -> thread_position_in_grid.x
                // sysval; pointer params are device buffers, base 0 for now.
                let mut i = 0u32;
                let mut p = LLVMGetFirstParam(f);
                while !p.is_null() {
                    let t = LLVMTypeOf(p);
                    if LLVMGetTypeKind(t) == llvm_sys::LLVMTypeKind::LLVMIntegerTypeKind {
                        let gid = nirrt_sysval_global_id_x(sh);
                        em.vals.insert(Emitter::key(p), Val::I32(gid));
                        println!("   arg{}: i32 -> gid sysval", i);
                    } else {
                        println!("   arg{}: <pointer> -> buffer base 0", i);
                    }
                    i += 1;
                    p = LLVMGetNextParam(p);
                }

                let mut bb = LLVMGetFirstBasicBlock(f);
                while !bb.is_null() {
                    let mut ins = LLVMGetFirstInstruction(bb);
                    while !ins.is_null() {
                        em.emit(ins);
                        ins = LLVMGetNextInstruction(ins);
                    }
                    bb = LLVMGetNextBasicBlock(bb);
                }

                let disasm = CString::new(format!("{}.disasm", fname)).unwrap();
                let mut isa: *mut c_char = std::ptr::null_mut();
                let mut size: usize = 0;
                let n = nirrt_compile(sh, G76_ARCH, G76_GPU_ID, disasm.as_ptr(), &mut isa, &mut size);
                println!("[kernel] compiled {} bytes of G76 ISA", n);
                if size > 0 && !isa.is_null() {
                    let bin = std::env::args()
                        .nth(2)
                        .unwrap_or_else(|| format!("{}.bin", disasm.to_string_lossy().trim_end_matches(".disasm")));
                    match std::fs::write(&bin, std::slice::from_raw_parts(isa as *const u8, size)) {
                        Ok(()) => println!("[kernel] ISA -> {}", bin),
                        Err(e) => eprintln!("[kernel] write {} failed: {}", bin, e),
                    }
                    nirrt_isa_free(isa);
                }
            }
            f = next;
        }
        LLVMContextDispose(ctx);
    }
}
