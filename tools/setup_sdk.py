"""Fetch, patch, build and stage the ReXGlue SDK used by the Fable III recomp.

    python tools/setup_sdk.py [--no-build]

1. Clones the SDK fork (https://github.com/himdo/rexglue-sdk, the one Fable II
   Recomp uses) into thirdparty/rexglue-sdk at the pinned commit, with its
   submodules. Needs git and network access on the first run only.
2. Applies thirdparty/rexglue-sdk-fable3.patch (Fable III fixes: imports,
   kernel stubs, Xenia 8db8b2e DXBC translator, resolve shaders, ...).
3. Builds the SDK (runtime, D3D12 GPU plugin, rexglue codegen tool) and
   installs it into out/sdk/win-amd64.

Run inside a Visual Studio x64 developer shell with clang, ninja and cmake on
PATH (build.cmd does all of that). No game content is read.
"""
import argparse
import subprocess
import sys
from pathlib import Path

SDK_URL = "https://github.com/himdo/rexglue-sdk.git"
SDK_COMMIT = "22ef700ec173234a8ed69398a3c91bb0726218a3"

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / "thirdparty" / "rexglue-sdk"
PATCH = ROOT / "thirdparty" / "rexglue-sdk-fable3.patch"


def run(*args, cwd=None, check=True):
    print("+", " ".join(str(a) for a in args), flush=True)
    result = subprocess.run([str(a) for a in args], cwd=cwd)
    if check and result.returncode != 0:
        sys.exit(f"setup_sdk: command failed (exit {result.returncode})")
    return result.returncode


def git_ok(*args):
    return subprocess.run(["git", "-C", str(SOURCE), *args],
                          capture_output=True).returncode == 0


def fetch():
    if not (SOURCE / ".git").exists():
        SOURCE.parent.mkdir(parents=True, exist_ok=True)
        run("git", "clone", "--no-checkout", SDK_URL, SOURCE)
    head = subprocess.run(["git", "-C", str(SOURCE), "rev-parse", "HEAD"],
                          capture_output=True, text=True).stdout.strip()
    if head != SDK_COMMIT:
        run("git", "-C", SOURCE, "fetch", "origin", SDK_COMMIT, check=False)
        run("git", "-C", SOURCE, "checkout", "--force", SDK_COMMIT)
    run("git", "-C", SOURCE, "submodule", "update", "--init", "--recursive")
    # libmspack is vendored at this commit; the SDK's thirdparty CMake treats a
    # dependency as present only when <dep>/.git exists.
    (SOURCE / "thirdparty" / "libmspack" / ".git").mkdir(parents=True, exist_ok=True)


def patch():
    # Already applied? (the reverse patch applies cleanly)
    if git_ok("apply", "--check", "--reverse", "--whitespace=nowarn", str(PATCH)):
        print("setup_sdk: Fable III patch already applied")
        return
    if not git_ok("apply", "--check", "--whitespace=nowarn", str(PATCH)):
        sys.exit("setup_sdk: thirdparty/rexglue-sdk has local changes that conflict with "
                 "the Fable III patch. Reset it with 'git -C thirdparty/rexglue-sdk "
                 "checkout --force " + SDK_COMMIT + "' and run again.")
    run("git", "-C", SOURCE, "apply", "--whitespace=nowarn", PATCH)


def build(config="Release"):
    build_dir = ROOT / "out" / "build" / "sdk"
    staged = ROOT / "out" / "sdk" / "win-amd64"
    if not (build_dir / "CMakeCache.txt").exists():
        run("cmake", "-S", SOURCE, "-B", build_dir, "-G", "Ninja",
            f"-DCMAKE_BUILD_TYPE={config}",
            "-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++",
            "-DCMAKE_C_FLAGS=-march=x86-64-v2 -g", "-DCMAKE_CXX_FLAGS=-march=x86-64-v2 -g",
            "-DREXGLUE_USE_D3D12=ON", "-DREXGLUE_USE_VULKAN=OFF",
            "-DREXGLUE_ENABLE_TRACY=OFF", "-DREXGLUE_ENABLE_FIDELITYFX=OFF",
            "-DREXGLUE_BUILD_TESTS=OFF", "-DREXGLUE_REGISTER_PACKAGE=OFF",
            "-DCMAKE_INSTALL_MESSAGE=NEVER")
    run("cmake", "--build", build_dir)
    run("cmake", "--install", build_dir, "--prefix", staged)
    # The install step does not carry the PDBs; keep them for debugging.
    native = SOURCE / "out" / "win-amd64"
    for pdb in native.glob("*.pdb"):
        (staged / "bin" / pdb.name).write_bytes(pdb.read_bytes())
    print(f"setup_sdk: SDK staged at {staged}")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--no-build", action="store_true",
                        help="only fetch and patch the SDK source")
    args = parser.parse_args()
    fetch()
    patch()
    if not args.no_build:
        # The game links against the Release SDK in every game configuration;
        # only the Release SDK ships the rexglue codegen tool.
        build("Release")


if __name__ == "__main__":
    main()
