"""Exercise the actual helper CLI with a synthetic native child, never gameplay."""
from pathlib import Path
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

launcher = Path(sys.argv[1]).resolve()
root = Path(tempfile.mkdtemp(prefix="sp2-shader-startup-"))
helper = root / "sp2recomp-RecompLauncher.exe"
shutil.copy2(launcher, helper)
compiler = Path(os.environ["WINDIR"]) / "Microsoft.NET/Framework64/v4.0.30319/csc.exe"
subprocess.run([str(compiler), "/nologo", "/target:exe", "/platform:x64",
                "/reference:System.Windows.Forms.dll", "/reference:System.Drawing.dll",
                "/out:" + str(root / "sp2-v552.exe"),
                str(Path(__file__).with_name("ShaderLaunchFixture.cs"))], check=True)
tools = root / "tools/shader-compiler"
tools.mkdir(parents=True)
(tools / "fixture-identity.txt").write_text("synthetic compiler", encoding="utf-8")
build = "592c7051a4e620563d0296096d8f0ac500000000000000000000000000000000"
images = {"main": b"synthetic main image", "sdk": b"synthetic sdk image"}
manifest = {k: {"build_id": build, "image_sha256": hashlib.sha256(v).hexdigest(),
                "image_size": len(v)} for k, v in images.items()}
manifest_path = root / "modules.json"
manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
checks = 0


def check(ok, message):
    global checks
    checks += 1
    assert ok, message


def data_for(name):
    data = root / name
    content_name = "content-" + "1" * 32
    content = data / "game" / content_name
    (content / "extract/romfs").mkdir(parents=True)
    (content / "extract/romfs/fixture.szs").write_bytes(b"synthetic asset")
    (content / "analysis").mkdir()
    for k, v in images.items():
        (content / "analysis" / (k + ".bin")).write_bytes(v)
    ns = "http://schemas.datacontract.org/2004/07/Sp2Recomp.Launcher"
    state = ET.Element("{" + ns + "}SetupState")
    values = {"Content": content_name, "Extras": "", "Manifest": hashlib.sha256(manifest_path.read_bytes()).hexdigest(),
              "Source": "fixture", "Version": "1"}
    for k, v in values.items():
        ET.SubElement(state, "{" + ns + "}" + k).text = v
    ET.ElementTree(state).write(data / "ready.xml", encoding="utf-8", xml_declaration=True)
    return data, content


def run(data, mode="--play", prep_exit=0, expected=0):
    env = os.environ.copy()
    env["SP2_LAUNCH_PROGRESS"] = "0"
    env["SP2_FIXTURE_PREP_EXIT"] = str(prep_exit)
    p = subprocess.run([str(helper), mode, "--data=" + str(data)], env=env,
                       capture_output=True, text=True, encoding="utf-8", timeout=30)
    check(p.returncode == expected, f"{mode}: {p.returncode}: {p.stdout} {p.stderr}")
    return p.stdout + p.stderr


def order(data):
    p = data / "order.log"
    return p.read_text().splitlines() if p.exists() else []


data, content = data_for("complete")
run(data)
check(order(data) == ["precompile", "game"], "Game started before precompilation")
progress = (data / "logs/launch-progress.log").read_text()
check("Verifying shader cache" in progress and "Starting the game" in progress,
      "Cache indexing/startup progress missing")
check(progress.index("Verifying shader cache") < progress.index("Starting the game"),
      "Game startup was reported before cache verification")
receipt = data / "cache/spirv/launcher-preparation-v1.xml"
check(receipt.exists(), "Complete preparation receipt missing")
run(data)
check(order(data) == ["precompile", "game", "game"], "Current cache compiled again")
# A valid PE overlay changes native binary bytes, length and timestamp, as an
# input/window update does; it must not change shader compatibility.
native = root / "sp2-v552.exe"
native.write_bytes(native.read_bytes() + b"input-only executable update")
previous = order(data)
run(data)
check(order(data) == previous + ["game"], "Input-only native update invalidated shaders")
# Prove the quick path does not enumerate or open stage files, even after that update.
runtime_cache = data / "cache/spirv/runtime"
runtime_cache.rename(runtime_cache.with_name("runtime-held"))
previous = order(data)
run(data)
check(order(data) == previous + ["game"], "Repeat Play scanned shader entries")
runtime_cache.with_name("runtime-held").rename(runtime_cache)
(content / "extract/romfs/fixture.szs").write_bytes(b"changed synthetic asset")
previous = order(data)
run(data)
check(order(data) == previous + ["game"], "Normal Play performed a full asset scan")
run(data, "--verify-shaders")
check(order(data)[-1:] == ["precompile"], "Manual verification launched gameplay")
spv = data / "cache/spirv/runtime/0011223344556677/0011223344556677.spv"
spv.write_bytes(b"x" * 20)
previous = order(data)
run(data)
check(order(data) == previous + ["game"], "Normal Play opened individual shader files")
run(data, "--verify-shaders")
check(spv.read_bytes()[:4] == bytes([3, 2, 35, 7]), "Manual verification did not repair fixture cache")
(tools / "fixture-identity.txt").write_text("changed compiler", encoding="utf-8")
run(data)
check(order(data)[-2:] == ["precompile", "game"], "Compiler change did not prepare first")
history = data / "cache/shader-history"
check(len(list(history.iterdir())) == 1, "Incompatible compiler cache was not preserved")
check((data / "preparation-mode.log").read_text().splitlines()[-1] == "verify", "Compiler change did not request validation")
# Change only the helper's embedded shader identity, preserving a runnable PE.
helper_bytes = helper.read_bytes()
prefix = "sp2-shaders-v1:".encode("utf-16-le")
offset = helper_bytes.index(prefix) + len(prefix)
identity = helper_bytes[offset:offset+128]
check(len(identity.decode("utf-16-le")) == 64, "Embedded shader identity missing")
replacement = ("0" if identity != ("0" * 64).encode("utf-16-le") else "1") * 64
helper.write_bytes(helper_bytes[:offset] + replacement.encode("utf-16-le") + helper_bytes[offset+128:])
run(data)
check(order(data)[-2:] == ["precompile", "game"], "Shader compatibility change did not prepare first")
check(len(list(history.iterdir())) == 2, "Previous shader-identity cache was not preserved")
previous = order(data)
run(data)
check(order(data) == previous + ["game"], "Unchanged shader identity checked again")
# Deleting the quick marker must not allow adoption of a known incompatible index.
quick_marker = data / "cache/spirv/launcher-quick-v1.xml"
quick_marker.rename(quick_marker.with_suffix(".changed-identity"))
helper.write_bytes(helper_bytes)
run(data)
check(order(data)[-2:] == ["precompile", "game"], "Shader identity rollback reused incompatible cache")
check(len(list(history.iterdir())) == 3, "Index compatibility was lost without the quick marker")
env = dict(line.split("=", 1) for line in (data / "environment.txt").read_text().splitlines())
check(env["NX_DATA_ROOT"] == str(content), "Preparation/game data roots differ")
check(env["NX_SHADER_COMPILER_ROOT"] == str(tools), "Compiler path differs")
check(env["NX_DISABLE_DYNAMIC_RESOLUTION"] == "1" and env["NX_SP2_ULTRAWIDE"] == "0", "Display defaults changed")
check(env["NX_MEM_LIMIT_GB"] == "10" and env["NX_LOG"] == str(data / "logs/game.log"), "Guard or restored log changed")
check(env["NX_SHADER_PREPARATION_PROGRESS"] == "" and env["NX_SHADER_PREPARATION_CANCEL"] == "",
      "Compiler progress/cancellation flags leaked into gameplay")
check(env["NX_SHADER_VERIFY"] == "", "Manual verification flag leaked into gameplay")

# Completed indexes from older builds are adopted once without a file-by-file
# check. A present invalid marker (canceled/partial preparation) must not adopt.
quick = data / "cache/spirv/launcher-quick-v1.xml"
quick.rename(quick.with_suffix(".previous"))
previous = order(data)
run(data)
check(order(data) == previous + ["game"], "Existing completed index was not adopted")
check(quick.exists(), "Quick completion marker missing")
previous = order(data)
receipt = data / "cache/spirv/launcher-preparation-v1.xml"
receipt.rename(receipt.with_suffix(".previous"))
run(data)
check(order(data) == previous + ["precompile", "game"], "Missing completion index did not prepare first")
data, _ = data_for("manual")
run(data, "--compile-shaders-only")
check(order(data) == ["precompile"], "Manual preparation started gameplay")
run(data)
check(order(data) == ["precompile", "game"], "Play did not reuse manual preparation")
run(data, "--verify-shaders")
check(order(data) == ["precompile", "game", "precompile"], "Verify/Repair did not run explicitly without gameplay")
run(data)
check(order(data)[-1:] == ["game"], "Verified cache not reused by Play")
for code, name, error in [(3, "canceled", "canceled"), (1, "failed", "failed")]:
    data, _ = data_for(name)
    text = run(data, prep_exit=code, expected=1)
    check(order(data) == ["precompile"], f"{name}: game started")
    check(not (data / "cache/spirv/launcher-preparation-v1.xml").exists(), f"{name}: marked complete")
    check(error in text, f"{name}: missing explanation")

data, _ = data_for("verify-canceled")
run(data)
run(data, "--verify-shaders", prep_exit=3, expected=1)
previous = order(data)
run(data)
check(order(data) == previous + ["precompile", "game"], "Canceled verification trusted the old index")
data, _ = data_for("partial")
run(data, prep_exit=2)
check(order(data) == ["precompile", "game"], "Partial result lost first-use fallback")
check(not (data / "cache/spirv/launcher-preparation-v1.xml").exists(), "Partial result marked complete")
run(data, prep_exit=2)
check(order(data) == ["precompile", "game", "precompile", "game"], "Partial result was not retried")
data, _ = data_for("integration")
run(data, "--integration-check")
check(order(data) == [], "Read-only integration check launched a child")
report = {"checks": checks, "result": "PASS", "gameplay_started": False, "evidence": str(root)}
(root / "results.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
print(json.dumps(report, indent=2))
