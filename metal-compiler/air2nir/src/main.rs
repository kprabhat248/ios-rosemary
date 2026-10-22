// air2nir v2: AIR bitcode -> Mesa NIR via the nirrt C facade -> G76 ISA.
//
// Covers tri.metal's three entry points:
//  - ck_* compute kernels: device-buffer zext/gep/load/fmul/fadd/fdiv/
//    store + u32 add/sub (v1.1 shape); i32 kernel params ->
//    thread_position_in_grid.x; buffer args base 0 until the descriptor
//    layer exists.
//  - vs_*: i32 params are vertex ids (gl_VertexID sysval); pointer labels
//    become vertex attributes in order; the AIR struct return is written
//    as NIR store_output varyings (gl_Position slot 0, generics after).
//  - fs_*: non-void return > 1 comp -> store_output(FRAG_RESULT_DATA0);
//    stage_in inputs stay unmapped until v2.1 (tri's fs doesn't read its).
//
// SSA is keyed by LLVMValueRef pointer identity: AIR bitcode values are
// unnamed, so textual names are not reliable keys.
//
// The NIR facade (shim/nirrt.c) is the GPU-agnostic hinge: swap shim +
// link line per GPU back end, keep this Rust half.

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
    fn nirrt_sysval_vertex_id(s: *mut c_char) -> NirDef;
    fn nirrt_ishl_imm_u32(s: *mut c_char, v: NirDef, shift: c_uint) -> NirDef;
    fn nirrt_imm_f32(s: *mut c_char, x: f32) -> NirDef;
    fn nirrt_splat_f32(s: *mut c_char, x: f32, comps: c_uint) -> NirDef;
    fn nirrt_imm_vec_f32(s: *mut c_char, xs: *const f32, comps: c_uint) -> NirDef;
    fn nirrt_load_global_f32(
        s: *mut c_char,
        addr: NirDef,
        comps: c_uint,
        align_mul: c_uint,
    ) -> NirDef;
    fn nirrt_load_input_f32(s: *mut c_char, loc: c_uint, comps: c_uint) -> NirDef;
    fn nirrt_fmul_f32(s: *mut c_char, a: NirDef, b: NirDef) -> NirDef;
    fn nirrt_fadd_f32(s: *mut c_char, a: NirDef, b: NirDef) -> NirDef;
    fn nirrt_fdiv_f32(s: *mut c_char, a: NirDef, b: NirDef) -> NirDef;
    fn nirrt_iadd_u32(s: *mut c_char, a: NirDef, b: NirDef) -> NirDef;
    fn nirrt_isub_u32(s: *mut c_char, a: NirDef, b: NirDef) -> NirDef;
    fn nirrt_store_global_f32(
        s: *mut c_char,
        val: NirDef,
        addr: NirDef,
        align_mul: c_uint,
    );
    fn nirrt_store_output_f32(s: *mut c_char, val: NirDef, loc: c_uint, comps: c_uint);
    fn nirrt_pad_zero_f32(s: *mut c_char, v: NirDef, dst_comps: c_uint) -> NirDef;
    fn nirrt_insert_imm_f32(
        s: *mut c_char,
        vec: NirDef,
        comps: c_uint,
        idx: c_uint,
        x: f32,
    ) -> NirDef;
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
const MESA_SHADER_VERTEX: c_int = 0;
const MESA_SHADER_FRAGMENT: c_int = 4;
const MESA_SHADER_KERNEL: c_int = 14;
// gl_varying slots (src/compiler/shader_enums.h)
const VARYING_SLOT_POS: c_uint = 0;
const VARYING_SLOT_VAR0: c_uint = 32;
const FRAG_RESULT_DATA0: c_uint = 4;

use llvm_sys::LLVMOpcode::*;

#[derive(Clone, Copy)]
enum Val {
    F32(NirDef, usize), // f32 scalar (1) or vector (2..4) SSA value
    I32(NirDef, usize), // u32 scalar (index math only)
    Addr(NirDef),       // byte address on a global device buffer
    AttrBuf(c_uint),    // VS pointer param = vertex attribute buffer k
    Attr(c_uint, c_uint), // VS: attribute k, comps
}

struct Emitter {
    sh: *mut c_char,
    vals: HashMap<usize, Val>,
    stage: c_int,
    // VS struct return under construction, keyed by SSA value
    structs: HashMap<usize, Vec<Option<Val>>>,
    // sequential insertvalue field counter (AIR fills fields in order)
    iv_seq: usize,
}

impl Emitter {
    unsafe fn key(v: LLVMValueRef) -> usize {
        v as usize
    }

    /// Resolve an f32 operand: an F32 SSA value, or a constant (splat
    /// broadcast to `comps` so NIR vector ops type-check).
    unsafe fn f32(&mut self, op: LLVMValueRef, tag: &str, comps: usize) -> Option<NirDef> {
        if LLVMIsConstant(op) == 1 {
            if let Some(c) = const_f32(op) {
                return Some(nirrt_splat_f32(self.sh, c, comps as u32));
            }
        }
        match self.vals.get(&Self::key(op)) {
            Some(Val::F32(d, _)) => Some(*d),
            _ => {
                eprintln!("   ! operand {:?} on {} not yet mapped", llvm_desc(op), tag);
                None
            }
        }
    }

    /// Resolve a u32 operand (index math; no i32 constants yet).
    unsafe fn i32(&mut self, op: LLVMValueRef, tag: &str) -> Option<NirDef> {
        if LLVMIsConstant(op) == 1 {
            eprintln!("   ! i32 constant on {} (v2 scope)", tag);
            return None;
        }
        match self.vals.get(&Self::key(op)) {
            Some(Val::I32(d, _)) => Some(*d),
            _ => {
                eprintln!(
                    "   ! i32 operand {:?} on {} not yet mapped",
                    llvm_desc(op), tag
                );
                None
            }
        }
    }

    unsafe fn emit(&mut self, ins: LLVMValueRef) {
        let dest = Self::key(ins);
        let opc = LLVMGetInstructionOpcode(ins);
        match opc {
            LLVMZExt => {
                // zext i32 idx -> i64: our address math stays in u32
                let n = LLVMGetOperand(ins, 0);
                let src = self
                    .vals
                    .get(&Self::key(n))
                    .and_then(|v| matches!(v, Val::I32(..)).then(|| match v {
                        Val::I32(d, c) => (*d, *c),
                        _ => unreachable!(),
                    }));
                match src {
                    Some((d, c)) => self.vals.insert(dest, Val::I32(d, c)),
                    None => {
                        eprintln!("   ! zext src not an i32 index (v2 scope)");
                        None
                    }
                };
            }
            LLVMGetElementPtr => {
                let ptr = self.vals.get(&Self::key(LLVMGetOperand(ins, 0))).copied();
                match ptr {
                    // VS: gep on an attribute buffer marks "attribute k"
                    Some(Val::AttrBuf(loc)) => {
                        let comps = vcomps(LLVMGetGEPSourceElementType(ins));
                        self.vals.insert(dest, Val::Attr(loc, comps as c_uint));
                    }
                    // global device buffer: address = idx << log2(elem bytes)
                    _ => {
                        let idx = self
                            .vals
                            .get(&Self::key(LLVMGetOperand(ins, 1)))
                            .copied();
                        let st = LLVMGetGEPSourceElementType(ins);
                        let shift = elem_size_log2(st)
                            .map(|s| s + vcomps(st).trailing_zeros());
                        match (idx, shift) {
                            (Some(Val::I32(gid, _)), Some(s)) => {
                                let addr = nirrt_ishl_imm_u32(self.sh, gid, s);
                                self.vals.insert(dest, Val::Addr(addr));
                            }
                            _ => eprintln!("   ! gep not indexable (v2 scope)"),
                        }
                    }
                }
            }
            LLVMLoad => {
                let ptr = self.vals.get(&Self::key(LLVMGetOperand(ins, 0))).copied();
                let comps = vcomps(LLVMTypeOf(ins));
                match ptr {
                    Some(Val::Addr(addr)) => {
                        let align = 4 * comps as u32;
                        if (1..=4).contains(&comps) {
                            let v =
                                nirrt_load_global_f32(self.sh, addr, comps as u32, align);
                            self.vals.insert(dest, Val::F32(v, comps));
                        } else {
                            eprintln!("   ! load comps {} unsupported", comps);
                        }
                    }
                    Some(Val::Attr(loc, c)) => {
                        // VS attribute read (pan_nir_lower_vs_inputs lowers)
                        let v = nirrt_load_input_f32(self.sh, loc, c.max(comps as c_uint));
                        self.vals.insert(dest, Val::F32(v, comps));
                    }
                    _ => eprintln!("   ! load from unsupported ptr (v2 scope)"),
                }
            }
            LLVMStore => {
                let dest_ty = LLVMTypeOf(LLVMGetOperand(ins, 0));
                let comps = vcomps(dest_ty);
                let val = self.f32(LLVMGetOperand(ins, 0), "store", comps);
                let ptr = self.vals.get(&Self::key(LLVMGetOperand(ins, 1))).copied();
                if let (Some(val), Some(Val::Addr(addr))) = (val, ptr) {
                    nirrt_store_global_f32(self.sh, val, addr, 4 * comps as u32);
                } else {
                    eprintln!("   ! store left unmapped (v2 scope)");
                }
            }
            LLVMFMul | LLVMFAdd | LLVMFDiv => {
                let comps = vcomps(LLVMTypeOf(ins));
                let a = self.f32(LLVMGetOperand(ins, 0), "arith", comps);
                let b = self.f32(LLVMGetOperand(ins, 1), "arith", comps);
                if let (Some(a), Some(b)) = (a, b) {
                    let v = match LLVMGetInstructionOpcode(ins) {
                        LLVMFMul => nirrt_fmul_f32(self.sh, a, b),
                        LLVMFAdd => nirrt_fadd_f32(self.sh, a, b),
                        _ => nirrt_fdiv_f32(self.sh, a, b),
                    };
                    self.vals.insert(dest, Val::F32(v, comps));
                }
            }
            LLVMAdd | LLVMSub => {
                let comps = vcomps(LLVMTypeOf(ins));
                let a = self.i32(LLVMGetOperand(ins, 0), "i32 arith");
                let b = self.i32(LLVMGetOperand(ins, 1), "i32 arith");
                if let (Some(a), Some(b)) = (a, b) {
                    let v = if LLVMGetInstructionOpcode(ins) == LLVMAdd {
                        nirrt_iadd_u32(self.sh, a, b)
                    } else {
                        nirrt_isub_u32(self.sh, a, b)
                    };
                    self.vals.insert(dest, Val::I32(v, comps));
                }
            }
            LLVMShuffleVector => {
                // v3 -> vec4 via <0,1,2,poison>-style masks; poison/new
                // components pad to 0.0 (tri's follow-up insertelement
                // overwrites them).
                let a = self.vals.get(&Self::key(LLVMGetOperand(ins, 0))).and_then(
                    |v| match v {
                        Val::F32(d, c) => Some((*d, *c)),
                        _ => None,
                    },
                );
                let dst = LLVMGetNumMaskElements(ins) as usize;
                if let Some((a, _)) = a {
                    // v2: only ascending prefix masks (-1/poison tail pads)
                    let mut ok = true;
                    for i in 0..dst {
                        let m = LLVMGetMaskValue(ins, i as c_uint);
                        if m == LLVMGetUndefMaskElem() {
                            continue;
                        }
                        if m as usize != i {
                            ok = false;
                            break;
                        }
                    }
                    if ok {
                        let v = nirrt_pad_zero_f32(self.sh, a, dst as c_uint);
                        self.vals.insert(dest, Val::F32(v, dst));
                        return;
                    }
                }
                eprintln!("   ! shufflevector beyond ascending mask (v2 scope)");
            }
            LLVMInsertElement => {
                // vec{idx} = const f32
                let dst = vcomps(LLVMTypeOf(ins));
                let idx = LLVMConstIntGetZExtValue(LLVMGetOperand(ins, 2)) as c_uint;
                let x = match const_f32(LLVMGetOperand(ins, 1)) {
                    Some(x) => x,
                    None => {
                        eprintln!("   ! insertelement non-const (v2 scope)");
                        return;
                    }
                };
                let vec = self
                    .vals
                    .get(&Self::key(LLVMGetOperand(ins, 0)))
                    .and_then(|v| match v {
                        Val::F32(d, _) => Some(*d),
                        _ => None,
                    })
                    .unwrap_or_else(|| nirrt_imm_vec_f32(self.sh, [0.0; 4].as_ptr(), dst as c_uint));
                let v = nirrt_insert_imm_f32(self.sh, vec, dst as c_uint, idx, x);
                self.vals.insert(dest, Val::F32(v, dst));
            }
            LLVMInsertValue => {
                // VS struct return construction: sequential field fills
                // (AIR builds the struct in order; op2 constant reads
                // crash inside LLVM on AIR bitcode, so we track order)
                let idx = self.iv_seq;
                self.iv_seq += 1;
                let val = {
                    let t = LLVMTypeOf(LLVMGetOperand(ins, 1));
                    let comps = vcomps(t);
                    self.f32(LLVMGetOperand(ins, 1), "insertvalue", comps)
                };
                let comps = vcomps(LLVMTypeOf(LLVMGetOperand(ins, 1)));
                let mut fields = match self
                    .structs
                    .get(&Self::key(LLVMGetOperand(ins, 0)))
                    .cloned()
                {
                    Some(v) => v,
                    None => vec![],
                };
                if fields.len() <= idx {
                    fields.resize(idx + 1, None);
                }
                fields[idx] = val.map(|v| Val::F32(v, comps));
                self.structs.insert(dest, fields);
            }
            LLVMRet => {
                let stage = self.stage;
                if stage == MESA_SHADER_KERNEL {
                    return; // void ret; compile() follows
                }
                let mut op = LLVMGetOperand(ins, 0);
                if op.is_null() {
                    return;
                }
                // VS: struct return -> per-field store_output
                if stage == MESA_SHADER_VERTEX {
                    if let Some(fields) = self.structs.get(&Self::key(op)).cloned() {
                        for (i, f) in fields.iter().enumerate() {
                            let Some(Val::F32(d, comps)) = f else {
                                eprintln!("   ! VS field {} unwritten", i);
                                continue;
                            };
                            let loc = if i == 0 {
                                VARYING_SLOT_POS
                            } else {
                                VARYING_SLOT_VAR0 + (i as c_uint - 1)
                            };
                            nirrt_store_output_f32(self.sh, *d, loc, *comps as c_uint);
                        }
                    } else if LLVMIsConstant(op) == 1 {
                        eprintln!("   ! VS ret constant struct (v2 scope)");
                    } else {
                        eprintln!("   ! VS ret not a built struct (v2 scope)");
                    }
                    return;
                }
                // FS: non-void return -> store_output color
                if stage == MESA_SHADER_FRAGMENT {
                    let comps = vcomps(LLVMTypeOf(op));
                    if !(1..=4).contains(&comps) {
                        eprintln!("   ! FS ret comps {} unsupported", comps);
                        return;
                    }
                    if LLVMIsConstant(op) == 1 {
                        // heterogeneous constant: read per component
                        let mut xs = [0.0f32; 4];
                        for i in 0..comps {
                            let el = LLVMGetAggregateElement(op, i as u32);
                            let mut loses = 0i32;
                            xs[i] = LLVMConstRealGetDouble(el, &mut loses) as f32;
                        }
                        let v = nirrt_imm_vec_f32(self.sh, xs.as_ptr(), comps as c_uint);
                        nirrt_store_output_f32(self.sh, v, FRAG_RESULT_DATA0, comps as c_uint);
                    } else if let Some(d) = self.f32(op, "ret", comps) {
                        nirrt_store_output_f32(self.sh, d, FRAG_RESULT_DATA0, comps as c_uint);
                    }
                    return;
                }
            }
            _ => eprintln!("   ! unhandled {:?}", llvm_desc(ins)),
        }
    }

}

/// Read an f32 constant straight from the constant object (its first
/// component for vectors).
unsafe fn const_f32(v: LLVMValueRef) -> Option<f32> {
    if LLVMIsConstant(v) != 1 {
        return None;
    }
    let el = if LLVMGetTypeKind(LLVMTypeOf(v))
        == llvm_sys::LLVMTypeKind::LLVMVectorTypeKind
    {
        LLVMGetAggregateElement(v, 0)
    } else {
        v
    };
    if el.is_null() {
        return None;
    }
    let mut loses = 0i32;
    Some(LLVMConstRealGetDouble(el, &mut loses) as f32)
}

/// Number of vector components the value carries (1 for scalars).
unsafe fn vcomps(t: LLVMTypeRef) -> usize {
    match LLVMGetTypeKind(t) {
        llvm_sys::LLVMTypeKind::LLVMVectorTypeKind => LLVMGetVectorSize(t) as usize,
        _ => 1,
    }
}

/// log2 of the scalar element type's size in bytes (for gep address math);
/// the caller adds log2(component count).
unsafe fn elem_size_log2(t: LLVMTypeRef) -> Option<u32> {
    let base = match LLVMGetTypeKind(t) {
        llvm_sys::LLVMTypeKind::LLVMVectorTypeKind => LLVMGetElementType(t),
        _ => t,
    };
    let size: u64 = match LLVMGetTypeKind(base) {
        llvm_sys::LLVMTypeKind::LLVMIntegerTypeKind => match LLVMGetIntTypeWidth(base) {
            8 => 1,
            16 => 2,
            32 => 4,
            64 => 8,
            _ => return None,
        },
        llvm_sys::LLVMTypeKind::LLVMHalfTypeKind => 2,
        llvm_sys::LLVMTypeKind::LLVMFloatTypeKind => 4,
        llvm_sys::LLVMTypeKind::LLVMDoubleTypeKind => 8,
        _ => return None,
    };
    Some(size.trailing_zeros() as u32)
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
    let path = std::env::args().nth(1).expect("usage: air2nir <file.air> [outdir]");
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
        let mname = CStr::from_ptr(LLVMGetModuleIdentifier(module, &mut mlen))
            .to_string_lossy()
            .into_owned();
        println!("-- air2nir v2 | {}", mname);

        let mut f = LLVMGetFirstFunction(module);
        while !f.is_null() {
            let next = LLVMGetNextFunction(f); // grab first: emit may not touch f
            let fname = fn_name(f);
            let (stage, skip) = if fname.starts_with("vs_") {
                (MESA_SHADER_VERTEX, false)
            } else if fname.starts_with("fs_") {
                (MESA_SHADER_FRAGMENT, false)
            } else if LLVMIsDeclaration(f) == 0
                && LLVMGetTypeKind(LLVMGetReturnType(LLVMGlobalGetValueType(f)))
                    == llvm_sys::LLVMTypeKind::LLVMVoidTypeKind
            {
                (MESA_SHADER_KERNEL, false)
            } else {
                (MESA_SHADER_KERNEL, true)
            };
            if !skip {
                println!("[entry] {} (stage {})", fname, stage);

                let sh = nirrt_shader_new(G76_ARCH, stage);
                let mut em = Emitter {
                    sh,
                    vals: HashMap::new(),
                    structs: HashMap::new(),
                    stage,
                    iv_seq: 0,
                };

                // Param map: kernel i32 -> thread_position_in_grid.x;
                // VS i32 -> vertex id; VS pointer params -> vertex
                // attributes in order; buffer args base 0 for now.
                let mut nth_ptr = 0u32;
                let mut i = 0u32;
                let mut p = LLVMGetFirstParam(f);
                while !p.is_null() {
                    let t = LLVMTypeOf(p);
                    match LLVMGetTypeKind(t) {
                        llvm_sys::LLVMTypeKind::LLVMIntegerTypeKind => {
                            let d = if stage == MESA_SHADER_VERTEX {
                                nirrt_sysval_vertex_id(sh)
                            } else {
                                nirrt_sysval_global_id_x(sh)
                            };
                            em.vals.insert(Emitter::key(p), Val::I32(d, 1));
                            println!("   arg{}: i32 -> id sysval", i);
                        }
                        llvm_sys::LLVMTypeKind::LLVMPointerTypeKind => {
                            if stage == MESA_SHADER_VERTEX {
                                em.vals.insert(
                                    Emitter::key(p),
                                    Val::AttrBuf(nth_ptr),
                                );
                                println!("   arg{}: attr buffer {}", i, nth_ptr);
                                nth_ptr += 1;
                            } else {
                                println!("   arg{}: buffer base 0", i);
                            }
                        }
                        _ => {
                            // FS stage_in-style params: unused in tri · v2.1
                            println!("   arg{}: <other> ignored (v2 scope)", i);
                        }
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
                println!("[entry] compiled {} bytes of G76 ISA", n);
                if size > 0 && !isa.is_null() {
                    match std::fs::write(
                        std::env::args().nth(2).unwrap_or_else(|| {
                            format!("{}.bin", disasm.to_string_lossy().trim_end_matches(".disasm"))
                        }),
                        std::slice::from_raw_parts(isa as *const u8, size),
                    ) {
                        Ok(()) => {}
                        Err(e) => eprintln!("   ! write failed: {}", e),
                    }
                    nirrt_isa_free(isa);
                }
            }
            f = next;
        }
        LLVMContextDispose(ctx);
    }
}
