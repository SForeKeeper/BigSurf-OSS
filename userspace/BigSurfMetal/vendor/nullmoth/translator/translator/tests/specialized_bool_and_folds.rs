use metal2vulkan::passes::{Stage, TransformOptions};

// VTMetalTransferSession shape (#112): the static initializer copies a bool and a uint function constant into
// globals; the kernel combines two compares of them with `and i1` and uses the result in a zext, a select and a
// branch. Specialized, the static-initializer fold turns the `and` into the integer literal `i1 0` or `i1 1`.
const VT_SHAPE: &str = r#"target triple = "air64_v27-apple-macosx15.7.0"

@_Z14_FC_isHighPower_real.MTL_FC_INIT_120_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@_Z16_FC_dstCVFourCC_real.MTL_FC_INIT_2_j = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@_ZL15_FC_isHighPower = internal unnamed_addr addrspace(2) global i8 0, align 1
@_ZL15_FC_dstCVFourCC = internal unnamed_addr addrspace(2) global i32 0, align 4

declare i1 @air.is_function_constant_defined(ptr addrspace(2))

define internal void @_GLOBAL__sub_I_vt() section "air.static_init" {
  %1 = load i32, ptr addrspace(2) @_Z16_FC_dstCVFourCC_real.MTL_FC_INIT_2_j, align 4
  %2 = load i8, ptr addrspace(2) @_Z14_FC_isHighPower_real.MTL_FC_INIT_120_b, align 1
  %3 = tail call i1 @air.is_function_constant_defined(ptr addrspace(2) @_Z16_FC_dstCVFourCC_real.MTL_FC_INIT_2_j)
  %4 = select i1 %3, i32 %1, i32 0
  store i32 %4, ptr addrspace(2) @_ZL15_FC_dstCVFourCC, align 4
  %5 = tail call i1 @air.is_function_constant_defined(ptr addrspace(2) @_Z14_FC_isHighPower_real.MTL_FC_INIT_120_b)
  %6 = icmp ne i8 %2, 0
  %7 = select i1 %5, i1 %6, i1 false
  %8 = zext i1 %7 to i8
  store i8 %8, ptr addrspace(2) @_ZL15_FC_isHighPower, align 1
  ret void
}

define void @k(ptr addrspace(1) %out) {
entry:
  %fourcc = load i32, ptr addrspace(2) @_ZL15_FC_dstCVFourCC, align 4
  %hp = load i8, ptr addrspace(2) @_ZL15_FC_isHighPower, align 1
  %is_hp = icmp ne i8 %hp, 0
  %is_fmt = icmp eq i32 %fourcc, 1983000886
  %both = and i1 %is_fmt, %is_hp
  %wide = zext i1 %both to i32
  %pick = select i1 %both, i32 30583, i32 13107
  %sum = add i32 %wide, %pick
  %slot = getelementptr inbounds i32, ptr addrspace(1) %out, i64 1
  store i32 %sum, ptr addrspace(1) %slot, align 4
  br i1 %both, label %on, label %off

on:
  store i32 185273099, ptr addrspace(1) %out, align 4
  br label %done

off:
  store i32 252645135, ptr addrspace(1) %out, align 4
  br label %done

done:
  ret void
}

!air.kernel = !{!0}
!air.function_constants = !{!5, !6}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"out"}
!5 = !{ptr addrspace(2) @_Z14_FC_isHighPower_real.MTL_FC_INIT_120_b, !"bool", !"_FC_isHighPower_real", i32 120, i1 false}
!6 = !{ptr addrspace(2) @_Z16_FC_dstCVFourCC_real.MTL_FC_INIT_2_j, !"uint", !"_FC_dstCVFourCC_real", i32 2, i1 false}
"#;

const ON: u32 = 185273099; // 0x0B0B0B0B, stored by the taken-when-true block
const OFF: u32 = 252645135; // 0x0F0F0F0F, stored by the taken-when-false block
const PICK_TRUE: u32 = 30583; // the select's arms
const PICK_FALSE: u32 = 13107;
const OP_CONSTANT: u32 = 43;
const OP_STORE: u32 = 62;
const OP_IADD: u32 = 128;
const OP_BRANCH_CONDITIONAL: u32 = 250;

fn translate(high_power: u8) -> Vec<u32> {
    let values = [(120, vec![high_power]), (2, 1983000886u32.to_le_bytes().to_vec())];
    let specialized = metal2vulkan::specialize_air_function_constants(VT_SHAPE, &values)
        .expect("specialize the VT shape");
    let spv = metal2vulkan::translate_native_no_retry_constructed_with_options(
        specialized.as_ref(),
        Stage::Kernel,
        TransformOptions::default(),
    )
    .unwrap_or_else(|e| panic!("isHighPower={high_power}: {e}"));
    if std::process::Command::new("spirv-val").arg("--version").output().is_ok() {
        metal2vulkan::tools::spirv_val_bytes(&spv, &std::env::temp_dir())
            .unwrap_or_else(|e| panic!("isHighPower={high_power}: spirv-val: {e}"));
    } else {
        eprintln!("spirv-val not runnable - the validation did NOT run");
    }
    assert_eq!(spv.len() % 4, 0);
    spv.chunks_exact(4)
        .map(|w| u32::from_le_bytes(w.try_into().unwrap()))
        .collect()
}

// (opcode, operands) of each instruction after the five-word header.
fn instructions(words: &[u32]) -> Vec<(u32, &[u32])> {
    let mut out = Vec::new();
    let mut at = 5;
    while at < words.len() {
        let count = (words[at] >> 16) as usize;
        assert!(count > 0 && at + count <= words.len(), "malformed SPIR-V at word {at}");
        out.push((words[at] & 0xffff, &words[at + 1..at + count]));
        at += count;
    }
    out
}

// Whether a store or an add uses the u32 constant `value` (an unused constant may stay declared).
fn uses_u32_constant(words: &[u32], value: u32) -> bool {
    let insts = instructions(words);
    let ids: Vec<u32> = insts
        .iter()
        .filter(|(op, operands)| *op == OP_CONSTANT && operands.len() == 3 && operands[2] == value)
        .map(|(_, operands)| operands[1])
        .collect();
    insts.iter().any(|(op, operands)| {
        matches!(*op, OP_STORE | OP_IADD) && operands.iter().any(|word| ids.contains(word))
    })
}

#[test]
fn a_folded_i1_and_specializes_for_both_values_of_a_bool_constant() {
    let on = translate(1);
    let off = translate(0);
    for (words, taken, dropped, pick, other, name) in [
        (&on, ON, OFF, PICK_TRUE, PICK_FALSE, "true"),
        (&off, OFF, ON, PICK_FALSE, PICK_TRUE, "false"),
    ] {
        assert!(uses_u32_constant(words, taken), "isHighPower={name}: the taken block's store is missing");
        assert!(!uses_u32_constant(words, dropped), "isHighPower={name}: the untaken block survived");
        assert!(uses_u32_constant(words, pick), "isHighPower={name}: the select took the wrong arm");
        assert!(!uses_u32_constant(words, other), "isHighPower={name}: the select kept both arms");
        assert!(
            !instructions(words).iter().any(|(op, _)| *op == OP_BRANCH_CONDITIONAL),
            "isHighPower={name}: the specialized branch did not fold"
        );
    }
}
