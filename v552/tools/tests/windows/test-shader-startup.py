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
receipt = data / "cache/spirv/launcher-preparation-v1.xml"
check(receipt.exists(), "Complete preparation receipt missing")
run(data)
check(order(data) == ["precompile", "game", "game"], "Current cache compiled again")
(content / "extract/romfs/fixture.szs").write_bytes(b"changed synthetic asset")
run(data)
check(order(data)[-2:] == ["precompile", "game"], "Changed assets did not prepare first")
spv = data / "cache/spirv/runtime/0011223344556677/0011223344556677.spv"
spv.write_bytes(b"x" * 20)
run(data)
check(order(data)[-2:] == ["precompile", "game"], "Invalid cache was accepted")
(tools / "fixture-identity.txt").write_text("changed compiler", encoding="utf-8")
run(data)
check(order(data)[-2:] == ["precompile", "game"], "Compiler change did not prepare first")
env = dict(line.split("=", 1) for line in (data / "environment.txt").read_text().splitlines())
check(env["NX_DATA_ROOT"] == str(content), "Preparation/game data roots differ")
check(env["NX_SHADER_COMPILER_ROOT"] == str(tools), "Compiler path differs")
check(env["NX_DISABLE_DYNAMIC_RESOLUTION"] == "1" and env["NX_SP2_ULTRAWIDE"] == "0", "Display defaults changed")
check(env["NX_MEM_LIMIT_GB"] == "10" and env["NX_LOG"] == str(data / "logs/game.log"), "Guard or restored log changed")
data, _ = data_for("manual")
run(data, "--compile-shaders-only")
check(order(data) == ["precompile"], "Manual preparation started gameplay")
run(data)
check(order(data) == ["precompile", "game"], "Play did not reuse manual preparation")
for code, name, error in [(3, "canceled", "canceled"), (1, "failed", "failed")]:
    data, _ = data_for(name)
    text = run(data, prep_exit=code, expected=1)
    check(order(data) == ["precompile"], f"{name}: game started")
    check(not (data / "cache/spirv/launcher-preparation-v1.xml").exists(), f"{name}: marked complete")
    check(error in text, f"{name}: missing explanation")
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
