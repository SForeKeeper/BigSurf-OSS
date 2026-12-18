"""Run the built xe_exec_ioctl and xe_vm_validate_should_retry against a full TT manager double.

Run with python3 -I test_exec_deadline.py <build-xe output>.
"""
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile


def main(build):
    # Use the fork-applied ioctl and policy from the same candidate. The
    # phase suite supplies their instrumentation and the ioctl's DRM doubles.
    here = Path(__file__).resolve().parent
    phase = runpy.run_path(str(here.parents[3] / "tools/tests/test_xe_exec_phase.py"))
    xe = build / "src/vendor/linux-6.14/drivers/gpu/drm/xe"
    vm = (xe / "xe_vm.c").read_text()
    timeout = vm.index("#define XE_VM_REBIND_RETRY_TIMEOUT_MS ")
    policy = vm.index("bool xe_vm_validate_should_retry(")
    retry = vm[timeout:vm.index("\n", timeout)] + "\n" + vm[policy:vm.index("\n}", policy) + 2]
    ioctl = (xe / "xe_exec.c").read_text()
    fixture = (here / "ExecPhaseTests.c").read_text()
    source = (fixture.replace("// ACTUAL_EP_DECLS", phase["decls"]())
              .replace("// ACTUAL_EP_SOURCE", phase["ep_source"]())
              .replace("// ACTUAL_XE_EXEC", ioctl[ioctl.index("static int xe_exec_fn("):]))
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        (tmp / "xe_vm_retry.inc").write_text(retry)
        path = tmp / "deadline.c"
        path.write_text(source)
        binary = tmp / "deadline"
        subprocess.run(["xcrun", "clang", "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function",
                        "-Wno-unused-variable", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-DTEST_EXEC_DEADLINE", "-DEDITED", path, "-o", binary], check=True)
        subprocess.run([binary, "nomem-off"], check=True, timeout=10)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
