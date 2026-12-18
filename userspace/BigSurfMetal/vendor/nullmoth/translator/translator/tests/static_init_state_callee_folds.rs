use metal2vulkan::passes::{Stage, TransformOptions};

// RenderBox shape: a uint4 function constant is split into globals by a static
// initializer, the entry packs one of them into a state struct, and an internal
// callee guards the unresolved visible call behind a bit of that state.
const STATE_CALLEE_SHAPE: &str = r#"target triple = "air64_v27-apple-macosx15.7.0"

%struct.State = type { i32 }

@_ZN5State13_shader_stateE.MTL_FC_INIT_0_Dv4_j = internal unnamed_addr addrspace(2) externally_initialized constant <4 x i32> undef, section "air.fc_initializer", align 16
@_ZL12shader_state.1 = internal unnamed_addr addrspace(2) global i32 0, align 4
@_ZL12shader_state.0 = internal unnamed_addr addrspace(2) global i32 0, align 4

declare void @custom_blend.MTL_UNRESOLVED_VISIBLE_FN(ptr addrspace(1)) local_unnamed_addr section "air.externally_defined"

define internal void @_GLOBAL__sub_I_state() section "air.static_init" {
  %1 = load <4 x i32>, ptr addrspace(2) @_ZN5State13_shader_stateE.MTL_FC_INIT_0_Dv4_j, align 16
  %2 = extractelement <4 x i32> %1, i64 0
  %3 = extractelement <4 x i32> %1, i64 1
  store i32 %2, ptr addrspace(2) @_ZL12shader_state.0, align 4
  store i32 %3, ptr addrspace(2) @_ZL12shader_state.1, align 4
  ret void
}

define internal void @composite(%struct.State %s0, %struct.State %s1, ptr addrspace(1) %out) {
  %w = extractvalue %struct.State %s1, 0
  %bit = and i32 %w, 1073741824
  %clear = icmp eq i32 %bit, 0
  br i1 %clear, label %builtin, label %custom

custom:
  call void @custom_blend.MTL_UNRESOLVED_VISIBLE_FN(ptr addrspace(1) %out)
  br label %done

builtin:
  store i32 1, ptr addrspace(1) %out, align 4
  br label %done

done:
  ret void
}

define void @k(ptr addrspace(1) %out) {
entry:
  %w0 = load i32, ptr addrspace(2) @_ZL12shader_state.0, align 4
  %w1 = load i32, ptr addrspace(2) @_ZL12shader_state.1, align 4
  %s0 = insertvalue %struct.State poison, i32 %w0, 0
  %s1 = insertvalue %struct.State poison, i32 %w1, 0
  call void @composite(%struct.State %s0, %struct.State %s1, ptr addrspace(1) %out)
  ret void
}

!air.kernel = !{!0}
!air.function_constants = !{!5}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"int", !"air.arg_name", !"out"}
!5 = !{ptr addrspace(2) @_ZN5State13_shader_stateE.MTL_FC_INIT_0_Dv4_j, !"uint4", !"_shader_state", i32 0, i1 true}
"#;

fn translate(word1: u32) -> Result<usize, String> {
    let mut state = vec![0u8; 16];
    state[4..8].copy_from_slice(&word1.to_le_bytes());
    let sp = metal2vulkan::specialize_air_function_constants(STATE_CALLEE_SHAPE, &[(0, state)])?;
    metal2vulkan::translate_native_no_retry_constructed_with_options(
        sp.as_ref(),
        Stage::Kernel,
        TransformOptions::default(),
    )
    .map(|spv| spv.len())
}

#[test]
fn clear_state_bit_folds_the_visible_call_inside_the_internal_callee() {
    let r = translate(0);
    assert!(
        matches!(r, Ok(n) if n > 0),
        "bit 30 clear => the custom_blend call in @composite is dead and must fold: {r:?}"
    );
}

#[test]
fn set_state_bit_keeps_the_visible_call_live_and_refused() {
    let r = translate(0x4000_0000);
    assert!(
        matches!(&r, Err(e) if e.contains("is called on a live path")),
        "bit 30 set must keep the unresolved call live and refused, got {r:?}"
    );
}
