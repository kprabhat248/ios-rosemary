// air2nir v0: load AIR (LLVM bitcode), walk functions, dump per-function
// air.* intrinsic call sites. First leg of the AIR -> NIR direct front-end.
use llvm_sys::bit_reader::LLVMParseBitcodeInContext2;
use llvm_sys::core::*;
use llvm_sys::LLVMOpcode::LLVMCall;
use llvm_sys::prelude::*;
use std::ffi::CString;
use std::os::raw::c_char;

fn value_name(v: LLVMValueRef) -> String {
    unsafe { std::ffi::CStr::from_ptr(LLVMGetValueName(v)).to_string_lossy().into_owned() }
}

fn cstr(p: *mut c_char) -> String {
    unsafe { std::ffi::CStr::from_ptr(p).to_string_lossy().into_owned() }
}

fn main() {
    let path = std::env::args().nth(1).expect("usage: air2nir <file.air>");
    let cpath = CString::new(path).unwrap();
    unsafe {
        let ctx = LLVMContextCreate();
        let mut mem: LLVMMemoryBufferRef = std::ptr::null_mut();
        let mut ebuf: *mut c_char = std::ptr::null_mut();
        LLVMCreateMemoryBufferWithContentsOfFile(cpath.as_ptr(), &mut mem, &mut ebuf);
        if mem.is_null() {
            eprintln!(" open failed: {}", (if ebuf.is_null() { "<none>" } else { "msg" }));
            std::process::exit(1);
        }
        let mut module: LLVMModuleRef = std::ptr::null_mut();
        if LLVMParseBitcodeInContext2(ctx, mem, &mut module) != 0 {
            eprintln!(" bitcode parse failed");
            std::process::exit(1);
        }
        println!("-- air2nir v0 | module: {}", value_name(module as llvm_sys::prelude::LLVMValueRef));

        let mut f = LLVMGetFirstFunction(module);
        while !f.is_null() {
            let fname = value_name(f);
            if LLVMIsDeclaration(f) != 1 {
                println!(" [fn] {}", fname);
                let mut bb = LLVMGetFirstBasicBlock(f);
                while !bb.is_null() {
                    let mut ins = LLVMGetFirstInstruction(bb);
                    while !ins.is_null() {
                        if LLVMGetInstructionOpcode(ins) == LLVMCall {
                            let callee = LLVMGetCalledValue(ins);
                            if !callee.is_null() {
                                let name = value_name(callee);
                                if name.starts_with("air.") && name.len() > 4 {
                                    let argc = LLVMGetNumArgOperands(ins);
                                    let ts = cstr(LLVMPrintTypeToString(LLVMTypeOf(ins)));
                                    println!("   {}  args={} ret={}", name, argc, ts);
                                }
                            }
                        }
                        ins = LLVMGetNextInstruction(ins);
                    }
                    bb = LLVMGetNextBasicBlock(bb);
                }
            }
            f = LLVMGetNextFunction(f);
        }
        LLVMContextDispose(ctx);
    }
}
