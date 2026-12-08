# Test configuration for uSEQ signal engine

# Define precompiled header path (relative to test directory)
test_pch_file = '../uSEQ/src/pch.h'

# Test compiler arguments (similar to standalone)
test_args = [
  '-DUSE_OWN_ARDUINO_STR',
  '-DUSE_STD_IO',
  '-DNO_ETL',
  '-D__not_in_flash(section)=',
  '-D__not_in_flash_func(x)=',
  '-DENABLE_SIGNAL_ENGINE',
  '-std=c++17'
]

# Firmware tests need flash storage + signal engine
firmware_test_args = test_args + ['-DENABLE_FLASH_STORAGE']
if get_option('enable_i2c')
  # Firmware is a by-value member of the native harness. Keep the test TU's
  # conditional struct layout identical to the linked firmware library.
  firmware_test_args += [
    '-DENABLE_I2C_NETWORKING',
    '-DENABLE_I2C_HOST',
    '-DENABLE_I2C_CLIENT',
  ]
endif

# Include directories
test_inc = include_directories('../uSEQ', '../uSEQ/src')

# Math library dependency
math_dep = declare_dependency(link_args : ['-lm'])

# ===== Signal Engine Tests =====

signal_engine_test_exe = executable(
  'test_signal_engine',
  sources : ['signal_engine/test_signal_engine.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('signal_engine_test', signal_engine_test_exe)

signal_engine_probe_exe = executable(
  'signal_engine_probe',
  sources : ['signal_engine/signal_engine_probe.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('signal_engine_probe_smoke', signal_engine_probe_exe)

# JSONL session-mode smoke test (conformance Layer 0 probe protocol)
probe_session_test = find_program('signal_engine/test_probe_session.sh')
test('signal_engine_probe_session_smoke', probe_session_test,
     args : [signal_engine_probe_exe.full_path()],
     depends : signal_engine_probe_exe)

signal_engine_golden_test_exe = executable(
  'test_signal_engine_golden',
  sources : ['signal_engine/test_signal_engine_golden.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('signal_engine_golden_test', signal_engine_golden_test_exe)

temporal_query_test_exe = executable(
  'test_temporal_query',
  sources : ['signal_engine/test_temporal_query.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('temporal_query_test', temporal_query_test_exe)

program_semantics_test_exe = executable(
  'test_program_semantics',
  sources : ['signal_engine/test_program_semantics.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('program_semantics_test', program_semantics_test_exe)

# ===== Signal Engine Phase 4 Tests =====

signal_engine_phase4_test_exe = executable(
  'test_signal_engine_phase4',
  sources : ['signal_engine/test_signal_engine_phase4.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('signal_engine_phase4_test', signal_engine_phase4_test_exe)

# ===== Flash Storage Tests =====

flash_storage_test_exe = executable(
  'test_flash_storage',
  sources : ['signal_engine/test_flash_storage.cpp'],
  include_directories : test_inc,
  cpp_args : firmware_test_args,
  cpp_pch : test_pch_file,
  dependencies : [firmware_dep, math_dep]
)

test('flash_storage_test', flash_storage_test_exe)

# ===== Firmware E2E Tests =====

firmware_e2e_test_exe = executable(
  'test_firmware_e2e',
  sources : ['firmware/test_firmware_e2e.cpp'],
  include_directories : test_inc,
  cpp_args : firmware_test_args,
  cpp_pch : test_pch_file,
  dependencies : [firmware_dep, math_dep]
)

test('firmware_e2e_test', firmware_e2e_test_exe, timeout: 60)

stream_config_capacity_test_exe = executable(
  'test_stream_config_capacity',
  sources : ['firmware/test_stream_config_capacity.cpp'],
  include_directories : test_inc,
  cpp_args : firmware_test_args,
  cpp_pch : test_pch_file,
  dependencies : [firmware_dep, math_dep]
)

test('stream_config_capacity_test', stream_config_capacity_test_exe)

json_cursor_test_exe = executable(
  'test_json_cursor',
  sources : ['firmware/test_json_cursor.cpp'],
  include_directories : test_inc,
  cpp_args : firmware_test_args,
  cpp_pch : test_pch_file,
  dependencies : [math_dep]
)

test('json_cursor_test', json_cursor_test_exe)

clock_sync_test_exe = executable(
  'test_clock_sync',
  sources : ['firmware/test_clock_sync.cpp'],
  include_directories : test_inc,
  cpp_args : firmware_test_args,
  cpp_pch : test_pch_file,
  dependencies : [firmware_dep, math_dep]
)

test('clock_sync_test', clock_sync_test_exe, timeout: 30)

firmware_e2e2_test_exe = executable(
  'test_firmware_e2e_part2',
  sources : ['firmware/test_firmware_e2e_part2.cpp'],
  include_directories : test_inc,
  cpp_args : firmware_test_args,
  cpp_pch : test_pch_file,
  dependencies : [firmware_dep, math_dep]
)

test('firmware_e2e_test_part2', firmware_e2e2_test_exe, timeout: 60)

# ===== Firmware Fuzz Tests =====

firmware_fuzz_test_exe = executable(
  'test_firmware_fuzz',
  sources : ['firmware/test_firmware_fuzz.cpp'],
  include_directories : test_inc,
  cpp_args : firmware_test_args,
  cpp_pch : test_pch_file,
  dependencies : [firmware_dep, math_dep]
)

test('firmware_fuzz_test', firmware_fuzz_test_exe, timeout: 120)

# ===== I2C Output Expander Simulation =====
# Compiles the production I2C network directly with the expander profile and
# connects host/client instances through a native fixed-capacity fake bus.
i2c_expander_test_args = test_args + [
  '-UENABLE_SIGNAL_ENGINE',
  '-DENABLE_I2C_NETWORKING',
  '-DENABLE_I2C_HOST',
  '-DENABLE_I2C_CLIENT',
  '-DUSEQHARDWARE_EXPANDER_OUT_0_1',
]

i2c_expander_test_exe = executable(
  'test_i2c_expander',
  sources : [
    'firmware/test_i2c_expander.cpp',
    '../uSEQ/src/firmware/factory_identity.cpp',
    '../uSEQ/src/firmware/i2c_network.cpp',
  ],
  include_directories : test_inc,
  cpp_args : i2c_expander_test_args,
  cpp_pch : test_pch_file,
  dependencies : math_dep,
)

test('i2c_expander_test', i2c_expander_test_exe, timeout: 30)

# ===== Wire Protocol Contract Tests =====
# Encodes the contract from docs/specs/wire-protocol.md. Most cases are
# tagged [.][!shouldfail] so they don't gate CI; implementing agents
# remove the tag as their work lands.

wire_protocol_contract_test_exe = executable(
  'test_wire_protocol_contract',
  sources : ['firmware/test_wire_protocol_contract.cpp'],
  include_directories : test_inc,
  cpp_args : firmware_test_args,
  cpp_pch : test_pch_file,
  dependencies : [firmware_dep, math_dep]
)

test('wire_protocol_contract_test', wire_protocol_contract_test_exe, timeout: 30)

# ===== Devtools Debug Protocol Contract Tests =====
# Encodes the contract for the devtools debug wire protocol.
# Tests exercise dt::handle_debug_message() actions: capabilities,
# configure, query, status.

devtools_contract_test_exe = executable(
  'test_devtools_contract',
  sources : ['firmware/test_devtools_contract.cpp'],
  include_directories : test_inc,
  cpp_args : test_args + ['-DUSEQ_DEVTOOLS=1'],
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, devtools_dep, math_dep]
)

test('devtools_contract_test', devtools_contract_test_exe, timeout: 30)

# ===== Live-Edit Slot Tests =====

live_edit_test_exe = executable(
  'test_live_edit',
  sources : ['signal_engine/test_live_edit.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('live_edit_test', live_edit_test_exe)

# ===== Signal Engine Robustness Tests =====

signal_engine_robustness_test_exe = executable(
  'test_signal_engine_robustness',
  sources : ['signal_engine/test_signal_engine_robustness.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('signal_engine_robustness_test', signal_engine_robustness_test_exe, timeout: 120)

# ===== Output Classification Tests =====

output_classification_test_exe = executable(
  'test_output_classification',
  sources : ['signal_engine/test_output_classification.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('output_classification_test', output_classification_test_exe)

# ===== UGen Tests =====

ugen_test_exe = executable(
  'test_ugens',
  sources : ['signal_engine/test_ugens.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('ugen_test', ugen_test_exe)

# ===== State Identity Tests =====

state_identity_test_exe = executable(
  'test_state_identity',
  sources : ['signal_engine/test_state_identity.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('state_identity_test', state_identity_test_exe)

# ===== Resource Reclamation Tests =====
# Regression suite for the recompile pipeline's fixed-pool hygiene
# (state slots, data tables, node pool, source arena) — audit F3/F4/F5/F8.

resource_reclaim_test_exe = executable(
  'test_resource_reclaim',
  sources : ['signal_engine/test_resource_reclaim.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('resource_reclaim_test', resource_reclaim_test_exe)

# ===== NodePool Traversal Adversarial Tests =====
# High-sharing DAGs must not fill the fixed DFS stack with duplicate pending
# nodes and silently lose reachable dependencies during GC/order rebuilding.

node_pool_traversal_test_exe = executable(
  'test_node_pool_traversal',
  sources : ['signal_engine/test_node_pool_traversal.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('node_pool_traversal_test', node_pool_traversal_test_exe)

# ===== P1 Compiler Correctness Tests =====
# Regression suite for the three v1.2.0 "silent wrong value" compiler bugs:
# time-varying vector elements, define-over-defstate, and >32 let bindings.

compiler_p1_test_exe = executable(
  'test_compiler_p1',
  sources : ['signal_engine/test_compiler_p1.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('compiler_p1_test', compiler_p1_test_exe)

# ===== v1.2.0 Audit Fix Regression Tests =====
# One test case per landed 2026-07 audit finding (A-series).

audit_fixes_test_exe = executable(
  'test_audit_fixes',
  sources : ['signal_engine/test_audit_fixes.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('audit_fixes_test', audit_fixes_test_exe, timeout: 60)

# ===== Exhaustive builtin/form catalogue conformance =====
# symbols.def is compiled into the test inventory.  Any new recognised symbol
# must receive an executable disposition and witness here before CI passes.

builtin_conformance_test_exe = executable(
  'test_builtin_conformance',
  sources : ['signal_engine/test_builtin_conformance.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('builtin_conformance_test', builtin_conformance_test_exe, timeout: 120)

# ===== Failure-mode tests (failure-model.md §2.1/§3/§5) =====

failure_mode_test_exe = executable(
  'test_failure_mode',
  sources : ['signal_engine/test_failure_mode.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('failure_mode_test', failure_mode_test_exe, timeout: 60)

# ===== Persistent output/state/reactive health diagnostics =====

health_diagnostics_test_exe = executable(
  'test_health_diagnostics',
  sources : ['signal_engine/test_health_diagnostics.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('health_diagnostics_test', health_diagnostics_test_exe, timeout: 60)

# ===== WASM Wrapper Projection/Purity Contract Tests =====

wasm_wrapper_projection_test_exe = executable(
  'test_wasm_wrapper_projection',
  sources : ['signal_engine/test_wasm_wrapper_projection.cpp',
             '../wasm/wasm_wrapper.cpp',
             '../wasm/wasm_host_session.cpp',
             '../wasm/wasm_evaluation.cpp',
             '../wasm/wasm_projection.cpp',
             '../wasm/wasm_probes.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('wasm_wrapper_projection_test', wasm_wrapper_projection_test_exe,
     timeout: 60)

# ===== Synth Compiler Domain Tests (synth-nodes.md / VAL-COMP-001..012,018,019) =====

synth_compiler_test_exe = executable(
  'test_synth_compiler',
  sources : ['signal_engine/test_synth_compiler.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('synth_compiler_test', synth_compiler_test_exe, timeout: 60)

# ===== Synth WASM ABI + Worker Response Tests (VAL-COMP-013..017) =====
# Versioned synth artefact ABI surface exposed from the generated
# interpreter WASM bundle, plus the native/WASM corpus equivalence
# asserted against the same serialisation path the WASM wrapper uses.

synth_wasm_abi_test_exe = executable(
  'test_synth_wasm_abi',
  sources : ['signal_engine/test_synth_wasm_abi.cpp'],
  include_directories : test_inc,
  cpp_args : test_args,
  cpp_pch : test_pch_file,
  dependencies : [signal_engine_dep, math_dep]
)

test('synth_wasm_abi_test', synth_wasm_abi_test_exe, timeout: 60)

# ===== osc/sine NodeDef Conformance Tests (VAL-DSP-001..014,016) ============
# Hand-written osc/sine NodeDef. This test target compiles ONLY
# nodedef/osc_sine.cpp — it does NOT link against signal_engine_dep,
# firmware_dep, or the interpreter. The separation is the build-graph
# evidence for VAL-DSP-016: the NodeDef target remains outside the
# interpreter and firmware link graphs.
#
# The WASM binary inspection that proves VAL-DSP-005 (imported shared memory,
# no exported memory, no blocking imports) is exercised by the separate
# NodeDef WASM build + inspector in nodedef/build_osc_sine_wasm.sh.

nodedef_inc = include_directories('../nodedef')
# Add the project root so the test can `#include "nodedef/osc_sine.h"`.
project_root_inc = include_directories('..')

osc_sine_nodedef_test_exe = executable(
  'test_osc_sine_nodedef',
  sources : ['signal_engine/test_osc_sine_nodedef.cpp',
             '../nodedef/osc_sine.cpp'],
  include_directories : [test_inc, nodedef_inc, project_root_inc],
  cpp_args : test_args,
  dependencies : [math_dep]
)

test('osc_sine_nodedef_test', osc_sine_nodedef_test_exe, timeout: 60)

# ===== osc/sine NodeDef WASM Binary Inspection (VAL-DSP-005/013/015/016) ====
# A shell-based contract test that greps the generated osc_sine.wasm text
# disassembly for the required memory-import / no-private-memory / no-blocking
# / separate-artefact guarantees. The test does NOT rebuild the WASM; it
# inspects whatever was produced by nodedef/build_osc_sine_wasm.sh.
#
# The wasm artefact lives at src-useq/wasm/osc_sine.wasm (gitignored); if it
# is missing the test fails with a clear "run the build script" message.

osc_sine_wasm_inspector = find_program('../scripts/inspect_osc_sine_wasm.sh')
# meson.project_source_root() (1.0+ equivalent of the deprecated
# meson.source_root()) returns the top of the src-useq tree, where the
# wasm/ directory lives.
wasm_artefact_path = meson.project_source_root() / 'wasm' / 'osc_sine.wasm'
test('osc_sine_wasm_inspection', osc_sine_wasm_inspector,
     args : [wasm_artefact_path],
     timeout: 30)

# Runtime smoke test: instantiate the NodeDef WASM against host-owned
# imported memory in Node.js and verify it renders finite, on-amplitude,
# on-frequency audio across multiple blocks. This complements the static
# binary inspection with end-to-end runtime evidence (VAL-DSP-005, 007,
# 008, 009).
node_bin = find_program('node')
osc_sine_wasm_smoke = find_program('../scripts/osc_sine_wasm_smoke.mjs')
test('osc_sine_wasm_smoke', node_bin,
     args : [osc_sine_wasm_smoke.full_path(), wasm_artefact_path],
     timeout: 30)

# ===== RP2040 Wokwi acceptance-runner contract =============================

python3 = find_program('python3')
wasm_manifest_contract = find_program('scripts/test_wasm_manifest.py')
test('wasm_manifest_contract', python3,
     args : [wasm_manifest_contract.full_path()], timeout: 30)

wokwi_runner_contract = find_program('scripts/test_run_wokwi_rp2040.py')
test('rp2040_wokwi_runner_contract', python3,
     args : [wokwi_runner_contract.full_path()], timeout: 30)

conformance_runner_contract = find_program('scripts/test_run_conformance.py')
test('conformance_runner_contract', python3,
     args : [conformance_runner_contract.full_path()], timeout: 30)

# Generated-record and orientation-doc truth gates. Both are pure git/stdlib so
# they run in the ordinary test environment, with no toolchain requirement.
capability_provenance = find_program('scripts/test_capability_provenance.py')
test('capability_provenance', python3,
     args : [capability_provenance.full_path()], timeout: 30)

doc_source_paths = find_program('scripts/test_doc_source_paths.py')
test('doc_source_paths', python3,
     args : [doc_source_paths.full_path()], timeout: 30)

# ===== Expander ring (vcv/docs/mini8o-expander-plan.md) =====

ring_test_exe = executable(
  'test_ring',
  sources : [
    'ring/test_ring.cpp',
    '../uSEQ/src/ring/ring_packet.cpp',
    '../uSEQ/src/ring/ring_node.cpp',
    '../uSEQ/src/ring/ring_router.cpp',
    '../uSEQ/src/ring/ring_streams.cpp',
    '../uSEQ/src/ring/ring_time.cpp',
  ],
  include_directories : test_inc,
  cpp_args : test_args,
  dependencies : [math_dep]
)

test('ring_test', ring_test_exe, timeout : 180)
