#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Bills of materials in CycloneDX 1.6 JSON: what is in the firmware, and what is in the update app's image.

    scripts/ci/sbom/sbom.py firmware --build-dir DIR --out FILE
    scripts/ci/sbom/sbom.py image --image NAME --arch ARCH --build-log FILE --out FILE
    scripts/ci/sbom/sbom.py validate FILE...
    scripts/ci/sbom/sbom.py --self-test

firmware  reads a finished build of firmware/rcp or firmware/rcp_esp32; needs ESP-IDF active (IDF_PATH, ninja). Espressif's esp-idf-sbom names
          the parts of ESP-IDF, this adds what it does not know: the origin of the radio driver, the compiler's
          libraries, the boot loader, and each closed library with its hash.
image     reads a built image of host/gateway_firmware; needs Docker. syft names the Alpine, Python and Go packages, this
          adds what was put into the base image without a package.

Each list is then compared with the build itself, by other means than those that made it, and a part that the list
does not name stops the job: for the firmware the linker maps and every source file the compiler read, for the image the
package databases and every program and library in it. Before that counts, the list is robbed of each part in turn, and
the comparison has to notice every time. Last, the list has to pass the CycloneDX schema and check_local_details.py.
What the lists cannot know: docs/LICENSING.md. The tools are fetched into build/sbom at the versions and hashes in this folder.
"""
import argparse
import copy
import hashlib
import json
import os
import pathlib
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.parse

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
WORK = ROOT / "build/sbom"
SPEC = "1.6"
OWN = "esphazigbeegw"                       # prefix of our own properties
OWN_PURL = "pkg:github/conorshore/esphazigbeegw"
DRIVER = ROOT / "third_party/_fetched/NoModem"
DRIVER_PURL = "pkg:github/jonathanmuller/nomodem"
DRIVER_LICENCES = {"esp_sdr": "GPL-3.0-or-later", "sdr_os": "AGPL-3.0-or-later"}
ADAPTED = ROOT / "third_party/esp32s3-zigbee-sdr"
# Libraries of the compiler, by file name, and the part of the list that stands for them.
COMPILER_LIBRARIES = {"libc.a": "VIRTPACKAGE-esp-libc-sbom-picolibc.yml", "libm.a": "VIRTPACKAGE-esp-libc-sbom-picolibc.yml",
                      "libgcc.a": "GCC-RUNTIME", "libstdc++.a": "GCC-RUNTIME", "libsupc++.a": "GCC-RUNTIME"}
# Libraries that a component of ESP-IDF builds from another project's source, longest path first.
INNER_LIBRARIES = [("esp-idf/mbedtls/mbedtls/tf-psa-crypto/", "SUBPACKAGE-mbedtls-mbedtls-tf-psa-crypto"),
                   ("esp-idf/mbedtls/mbedtls/", "SUBMODULE-mbedtls-mbedtls")]


class Incomplete(Exception):
    """The list does not name everything that is in the build, or cannot be made."""


def need(condition, message):
    if not condition:
        raise Incomplete(message)


def run(*command, **kwargs):
    return subprocess.run([str(c) for c in command], check=True, stdout=subprocess.PIPE, **kwargs).stdout


def sha256(path):
    return hashlib.sha256(pathlib.Path(path).read_bytes()).hexdigest()


def git(*args, cwd=ROOT):
    return run("git", "-C", cwd, *args).decode().strip()


# ---- the tools ------------------------------------------------------------------------------------------

def python_tools():
    """The Python of a virtual environment with requirements.txt. Made aside and then renamed, so that two runs at the
    same time do not disturb each other."""
    wanted = HERE / "requirements.txt"
    version = "-".join(map(str, sys.version_info[:2]))
    venv, python = WORK / f"venv-{version}-{sha256(wanted)[:12]}", "bin/python"
    if not venv.is_dir():
        aside = WORK / f"{venv.name}.{os.getpid()}"
        subprocess.run([sys.executable, "-m", "venv", str(aside)], check=True)
        subprocess.run([str(aside / python), "-m", "pip", "install", "--quiet", "--disable-pip-version-check",
                        "--require-hashes", "--only-binary", ":all:", "-r", str(wanted)], check=True)
        try:
            aside.rename(venv)
        except OSError:                     # the other run was faster
            shutil.rmtree(aside)
    return venv / python


def program(name):
    """A program of downloads.txt, fetched once and checked against its SHA-256."""
    system = f"{platform.system()}-{platform.machine()}"
    lines = [line.split() for line in (HERE / "downloads.txt").read_text().splitlines() if not line.startswith("#")]
    found = [(digest, url) for tool, where, digest, url in lines if (tool, where) == (name, system)]
    need(found, f"no {name} for {system} in scripts/ci/sbom/downloads.txt")
    digest, url = found[0]
    folder = WORK / f"{name}-{digest[:12]}"
    if not (folder / name).is_file():
        need(url.startswith("https://"), f"{url} is not https")
        folder.mkdir(parents=True, exist_ok=True)
        archive = folder / f"archive-{os.getpid()}.tar.gz"
        subprocess.run(["curl", "-sSfL", "--retry", "3", "-o", str(archive), url], check=True)
        need(sha256(archive) == digest, f"the SHA-256 of {name} is not the one in downloads.txt")
        with tarfile.open(archive) as tar:
            data = tar.extractfile(name).read()
        unpacked = folder / f"{name}-{os.getpid()}"
        unpacked.write_bytes(data)
        unpacked.chmod(0o755)
        unpacked.rename(folder / name)
        archive.unlink()
    return folder / name


VALIDATE = """
import sys
from cyclonedx.schema import SchemaVersion
from cyclonedx.validation.json import JsonStrictValidator
error = JsonStrictValidator(SchemaVersion.from_version(sys.argv[1])).validate_str(open(sys.argv[2], encoding="utf-8").read())
sys.exit(f"{sys.argv[2]} is not valid CycloneDX {sys.argv[1]}: {error}" if error else 0)
"""


def validate(path):
    """The CycloneDX schema, and references that lead somewhere, which the schema does not check."""
    subprocess.run([str(python_tools()), "-c", VALIDATE, SPEC, str(path)], check=True)
    doc = json.loads(pathlib.Path(path).read_text())
    refs = [c["bom-ref"] for c in everything(doc)] + [doc["metadata"]["component"]["bom-ref"]]
    need(len(refs) == len(set(refs)), f"{path}: a bom-ref is used twice")
    lost = {r for d in doc["dependencies"] for r in [d["ref"], *d.get("dependsOn", [])]} - set(refs)
    need(not lost, f"{path}: dependencies on parts that are not listed: {sorted(lost)[:5]}")


# ---- both lists -----------------------------------------------------------------------------------------

def everything(doc):
    """All components, nested ones included."""
    todo = list(doc["components"])
    while todo:
        component = todo.pop()
        todo += component.get("components", [])
        yield component


def by_ref(doc):
    return {c["bom-ref"]: c for c in everything(doc)}


def prop(name, value):
    return {"name": f"{OWN}:{name}", "value": value}


def licence(expression):
    return [{"expression": expression, "acknowledgement": "declared"}]


def write(doc, out):
    doc["specVersion"] = SPEC
    doc["$schema"] = f"http://cyclonedx.org/schema/bom-{SPEC}.schema.json"
    doc["metadata"]["tools"]["components"].append(
        {"type": "application", "name": "scripts/ci/sbom/sbom.py", "version": git("rev-parse", "HEAD"),
         "purl": f"{OWN_PURL}@{git('rev-parse', 'HEAD')}#scripts/ci/sbom/sbom.py"})
    for component in everything(doc):       # names of authors may stay, their e-mail addresses go
        for key in ("author", "publisher"):
            if key in component:
                component[key] = re.sub(r"\s*<[^>]*>|\S+@\S+", "", component[key]).strip()
                if not component[key]:
                    del component[key]
    out = pathlib.Path(out)
    out.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(doc, indent=1, ensure_ascii=False) + "\n"
    subprocess.run([sys.executable, str(HERE.parent / "check_local_details.py"), "--stdin", out.name], check=True,
                   input=text.encode())
    out.write_text(text)
    validate(out)
    print(f"{out.name}: {sum(1 for _ in everything(doc))} parts, valid CycloneDX {SPEC}")


def prove(doc, comparison, names):
    """The comparison must notice when any one part it relies on is taken off the list."""
    for ref in names:
        robbed = copy.deepcopy(doc)
        holders = [robbed, *everything(robbed)]
        for holder in holders:
            if "components" in holder:
                holder["components"] = [c for c in holder["components"] if c["bom-ref"] != ref]
        try:
            comparison(robbed)
        except Incomplete:
            continue
        raise Incomplete(f"the comparison does not notice that {ref} is missing: it proves nothing")
    print(f"compared with the build: {len(names)} parts, and each one's absence is noticed")


# ---- the firmware ---------------------------------------------------------------------------------------

class Build:
    """What a finished ESP-IDF build says about itself."""

    def __init__(self, folder, loader=False):
        self.folder = pathlib.Path(folder).resolve()
        self.about = json.loads((self.folder / "project_description.json").read_text())
        self.loader = loader
        self.map = (self.folder / f"{self.about['project_name']}.map").read_text(errors="replace")

    def path(self, text):
        return pathlib.Path(os.path.normpath(self.folder / text))

    def linked(self):
        """Every archive the linker took something from, and every object file it was given."""
        head = self.map.split("\nMemory Configuration", 1)[0]
        archives = set(re.findall(r"^(\S+\.a)\(\S+\)", head, re.M))
        need(len(archives) > 5, "the linker map names hardly any archive: its form has changed")
        objects = {p for p in re.findall(r"^LOAD (.+)$", self.map, re.M) if not p.endswith(".a")}
        return sorted(archives), sorted(objects)

    def sources(self):
        """Every file the compiler read, from ninja's record of dependencies."""
        text = run("ninja", "-C", self.folder, "-t", "deps").decode()
        files = {self.path(line.strip()) for line in text.splitlines() if line.startswith("    ")}
        need(len(files) > 100, "ninja knows hardly any source file: was this directory built?")
        return files


def inside(path, folder):
    """The path below the folder, or None."""
    try:
        return path.relative_to(pathlib.Path(folder).resolve()).as_posix()
    except ValueError:
        return None


def component_ref(name):
    return "COMPONENT-" + name.replace("_", "-")


def archive_part(build, text):
    """(the part of the list that an archive in the linker map belongs to, the file if it came ready-made)"""
    path = build.path(text)
    below = inside(path, build.folder)
    if below:
        for prefix, ref in INNER_LIBRARIES:
            if below.startswith(prefix):
                return ref, None
        m = re.fullmatch(r"esp-idf/([^/]+)/lib\1\.a", below)
        need(m, f"{below} is linked, and nothing says which part it belongs to (INNER_LIBRARIES)")
        return ("BOOTLOADER" if build.loader and m[1] == "main" else component_ref(m[1])), None
    below = inside(path, build.about["idf_path"])
    m = re.match(r"components/([^/]+)/", below or "")
    if m:
        return ("SUBMODULE-esp-phy-lib" if m[1] == "esp_phy" else component_ref(m[1])), path
    toolchain = pathlib.Path(build.about["c_compiler"]).parents[1]
    need(inside(path, toolchain), f"{path.name} is linked from a place that belongs to no known part")
    need(path.name in COMPILER_LIBRARIES, f"{path.name} of the compiler is linked and not named (COMPILER_LIBRARIES)")
    return COMPILER_LIBRARIES[path.name], None


def source_part(build, path):
    """The part of the list that a source file belongs to, or None for the build's own files and the compiler's."""
    if inside(path, build.folder) or inside(path, pathlib.Path(build.about["c_compiler"]).parents[1]):
        return None
    if inside(path, build.about["idf_path"]):
        return "FRAMEWORK-esp-idf"
    below = inside(path, DRIVER)
    if below:
        if below.startswith("third_party/esp-sdr/"):
            return "ESP-SDR"
        m = re.match(r"components/([^/]+)/", below)
        need(m, f"{below} of the radio driver's repository is compiled and not named")
        return component_ref(m[1])
    if inside(path, ADAPTED):
        return "ESP32S3-ZIGBEE-SDR"
    below = inside(path, ROOT)
    if (below or "").startswith("firmware/warnings/idf_libc/"):
        return None                         # pragmas of ours around ESP-IDF's own headers, no code
    m = re.match(r"firmware/(?:components(?:_esp32)?/([^/]+)|rcp(?:_esp32)?/(main)|rcp(?:_esp32)?/managed_components/([^/]+))/", below or "")
    need(m, f"{below or path.name} is compiled into the firmware and belongs to no known part")
    return component_ref(m[1] or m[2] or m[3])


def compare_firmware(doc, builds, used):
    """used: {part: files that came ready-made}, from the linker maps and the compiler's inputs."""
    listed = by_ref(doc)
    for ref, files in used.items():
        need(ref in listed, f"the firmware contains {ref}, and the list does not name it")
        hashes = {h["content"] for c in listed[ref].get("components", []) for h in c.get("hashes", [])}
        for path in files:
            need(sha256(path) in hashes, f"the firmware links {path.name}, and {ref} does not list it")
    for component in everything(doc):
        if component["type"] != "file":
            need(component.get("version") and component.get("purl"), f"{component['name']} has no version or no origin")


def other_projects(idf):
    """{folder: part} for the projects that ESP-IDF carries inside its components: its submodules, and the FreeRTOS kernel."""
    text = (pathlib.Path(idf) / ".gitmodules").read_text()
    paths = [p for p in re.findall(r"^\s*path = (\S+)$", text, re.M) if p.startswith("components/")]
    need(len(paths) > 5, ".gitmodules of ESP-IDF names hardly any submodule: its form has changed")
    return {"components/freertos/FreeRTOS-Kernel/": "SUBPACKAGE-freertos-FreeRTOS-Kernel",
            **{p + "/": "SUBMODULE-" + re.sub(r"[/_]", "-", p.removeprefix("components/")) for p in paths}}


def used_parts(builds):
    used = {"ESP-SDR": set(), "ESP32S3-ZIGBEE-SDR": set()}
    for build in builds:
        archives, objects = build.linked()
        idf = build.about["idf_path"]
        foreign = other_projects(idf)
        for text in archives:
            ref, ready_made = archive_part(build, text)
            used.setdefault(ref, set()).update([ready_made] if ready_made else [])
        for text in objects:
            need(re.fullmatch(r"CMakeFiles/\w+\.elf\.dir/project_elf_src_\w+\.c\.obj", text),
                 f"{text} is linked and belongs to no known part")
        for path in build.sources():
            ref = source_part(build, path)
            below = inside(path, idf) or ""
            for folder, inner in foreign.items() if below.endswith(".c") else ():
                # Compiled is not linked: only if the linker took something from the component it is in.
                if below.startswith(folder) and component_ref(folder.split("/")[1]) in used:
                    used.setdefault(inner, set())
            if ref == "FRAMEWORK-esp-idf" or ref in ("ESP-SDR", "ESP32S3-ZIGBEE-SDR"):
                used.setdefault(ref, set())
            elif ref:                       # compiled; it counts as a part of the firmware if the linker took from it
                need(ref in (component_ref(n) for n in build.about["build_component_info"]),
                     f"{ref} is compiled, and the build does not know it as a component")
    return used


def espressif(build, name):
    out = WORK / f"esp-idf-sbom-{name}.json"
    # --no-sync-excluded-cves and a home directory of its own: otherwise the result depends on a file that the tool fetches
    # from a moving branch, or on the copy that an earlier run left in the home directory.
    home = WORK / "home"
    home.mkdir(exist_ok=True)
    environment = {**os.environ, "HOME": str(home),
                   "GIT_CONFIG_GLOBAL": os.environ.get("GIT_CONFIG_GLOBAL") or str(pathlib.Path.home() / ".gitconfig")}
    subprocess.run([str(python_tools()), "-m", "esp_idf_sbom", "--no-progress", "create", "--rem-unused", "--rem-config",
                    "--no-sync-excluded-cves", "--format", f"cyclonedx-json@{SPEC}", "-o", str(out),
                    str(build.folder / "project_description.json")], check=True, env=environment)
    return json.loads(out.read_text())


def rename(doc, old, new):
    """A new bom-ref, everywhere."""
    text = json.dumps(doc)
    return json.loads(text.replace(json.dumps(old), json.dumps(new)))


def firmware(args):
    app = Build(args.build_dir)
    loader = Build(app.folder / "bootloader", loader=True)
    project = app.about["project_name"]
    need(project in ("rcp", "rcp_esp32"), "this is not a build of firmware/rcp or firmware/rcp_esp32")
    commit, version = git("rev-parse", "HEAD"), app.about["project_version"]
    driver = re.search(r"^REV=([0-9a-f]{40})$", (ROOT / "scripts/fetch-deps.sh").read_text(), re.M)[1]
    need(git("rev-parse", "HEAD", cwd=DRIVER) == driver and not git("status", "--porcelain", cwd=DRIVER),
         "the radio driver is not the unmodified pinned commit")

    doc = espressif(app, "app")
    second = rename(espressif(loader, "bootloader"), "COMPONENT-main", "BOOTLOADER")
    root = "PROJECT-" + project.replace("_", "-")

    # The boot loader is linked on its own, partly from the same components.
    known = by_ref(doc)
    doc["components"] += [c for c in second["components"] if c["bom-ref"] not in known]
    edges = {d["ref"]: set(d.get("dependsOn", [])) for d in doc["dependencies"]}
    for d in second["dependencies"]:
        ref = "BOOTLOADER" if d["ref"] == second["metadata"]["component"]["bom-ref"] else d["ref"]
        edges.setdefault(ref, set()).update(r for r in d.get("dependsOn", []) if r != ref)
    edges[root].add("BOOTLOADER")
    parts = by_ref(doc)
    parts["BOOTLOADER"].update({"type": "firmware", "name": "second-stage boot loader"})

    # Our own components, and those of the radio driver, which Espressif's tool knows by name only.
    for name, info in app.about["build_component_info"].items():
        part = parts.get(component_ref(name))
        if not part:
            continue
        folder = pathlib.Path(info["dir"]).resolve()
        if inside(folder, DRIVER):
            need(name in DRIVER_LICENCES, f"{name} of the radio driver is linked, and its licence is not recorded here")
            part.update({"version": driver, "purl": f"{DRIVER_PURL}@{driver}#{inside(folder, DRIVER)}",
                         "licenses": licence(DRIVER_LICENCES[name]), "description": "Radio driver of the NoModem project"})
        elif inside(folder, ROOT) and not inside(folder, ROOT / "firmware" / project / "managed_components"):
            part.update({"version": version, "purl": f"{OWN_PURL}@{commit}#{inside(folder, ROOT)}",
                         "licenses": licence("AGPL-3.0-or-later")})
    upstream = re.search(r"^Commit: ([0-9a-f]{40})", (DRIVER / "third_party/esp-sdr/UPSTREAM.txt").read_text(), re.M)[1]
    adapted = re.search(r"Commit: `([0-9a-f]{40})`", (ADAPTED / "README.md").read_text())[1]
    toolchain = parts["TOOLCHAIN-xtensa-esp-elf"]
    gcc = re.search(r"/lib/gcc/[\w-]+/(\d+\.\d+\.\d+)/", app.map)[1]
    toolchain["scope"] = "excluded"         # it makes the firmware and is not in it
    doc["components"] += [
        {"type": "library", "bom-ref": "ESP-SDR", "name": "esp-sdr", "version": upstream,
         "purl": f"pkg:github/espargos/esp-sdr@{upstream}", "licenses": licence("GPL-3.0-only"),
         "description": "Origin of the radio driver; its tables are compiled in unchanged" if project == "rcp" else
                        "Origin of a linker script of the radio driver"},
        {"type": "library", "bom-ref": "ESP32S3-ZIGBEE-SDR", "name": "esp32s3-zigbee-sdr", "version": adapted,
         "purl": f"pkg:github/daniloc/esp32s3-zigbee-sdr@{adapted}", "licenses": licence("MIT"),
         "description": "zb_phy and sdr_radio contain code adapted from it"},
        {"type": "library", "bom-ref": "GCC-RUNTIME", "name": "gcc", "version": gcc,
         "description": "libgcc and libstdc++, linked from the toolchain", "cpe": f"cpe:2.3:a:gnu:gcc:{gcc}:*:*:*:*:*:*:*",
         "purl": toolchain["purl"] + "#gcc", "licenses": licence("GPL-3.0-or-later WITH GCC-exception-3.1")}]
    edges.setdefault("COMPONENT-esp-sdr" if project == "rcp" else "COMPONENT-sdr-radio", set()).add("ESP-SDR")
    for ref in ("COMPONENT-zb-phy", "COMPONENT-sdr-radio"):
        edges.setdefault(ref, set()).add("ESP32S3-ZIGBEE-SDR")
    edges[root].add("GCC-RUNTIME")
    libc = parts["VIRTPACKAGE-esp-libc-sbom-picolibc.yml"]
    libc.update({"name": "picolibc", "purl": f"pkg:github/picolibc/picolibc@{libc['version']}",
                 "description": "C library, linked from the toolchain"})
    said = re.search(r'define __PICOLIBC_VERSION__ "([\d.]+)"',
                     (pathlib.Path(app.about["c_compiler"]).parents[1] / "picolibc/include/picolibc.h").read_text())[1]
    need(said == libc["version"], f"ESP-IDF says picolibc {libc['version']}, the toolchain has {said}")

    # The closed libraries: nobody outside Espressif can say what is in them, but which files they are is known.
    used = used_parts([app, loader])
    parts, closed = by_ref(doc), []
    for ref, files in sorted(used.items()):
        need(ref in parts, f"the firmware contains {ref}, and the list does not name it")
        for path in sorted(files):
            parts[ref].setdefault("components", []).append(
                {"type": "file", "bom-ref": f"FILE-{path.name}", "name": path.name,
                 "hashes": [{"alg": "SHA-256", "content": sha256(path)}],
                 "properties": [prop("form", "supplied as a binary, contents unknown")]})
            closed.append(f"FILE-{path.name}")

    image = app.folder / f"{project}.bin"
    doc["metadata"]["component"].update(
        {"type": "firmware", "name": "esphazigbeegw-rcp", "version": version, "purl": f"{OWN_PURL}@{commit}#firmware/{project}",
         "licenses": licence("AGPL-3.0-or-later"), "hashes": [{"alg": "SHA-256", "content": sha256(image)}],
         "description": f"The hash is that of the application image ({image.name} of this build)"})
    doc["dependencies"] = [{"ref": ref, "dependsOn": sorted(on)} for ref, on in sorted(edges.items())]
    doc["compositions"] = [{"aggregate": "unknown", "assemblies": closed}]
    compare_firmware(doc, [app, loader], used)
    prove(doc, lambda robbed: compare_firmware(robbed, [app, loader], used), [*sorted(used), *closed])
    write(doc, args.out)


# ---- the image of the update app ------------------------------------------------------------------------

# Runs inside the image, without the network, as its own Python: what is there, whatever a scanner may think.
INVENTORY = r"""
import csv, importlib.metadata, json, os, re, sys
sys.path.insert(0, "/opt/app")
import esptool.cmds, paho.mqtt.client, serial
from gateway_firmware import board, mqtt, service
mapped = {os.path.realpath(l.split()[-1]) for l in open("/proc/self/maps") if "/" in l}
packages, owner, folder = [], {}, ""
for line in open("/lib/apk/db/installed", errors="replace"):
    key, value = line[:2], line[2:].rstrip("\n")
    if key == "P:": packages.append([value, ""])
    elif key == "V:": packages[-1][1] = value
    elif key == "F:": folder = "/" + value
    elif key == "R:": owner[os.path.realpath(folder) + "/" + value] = packages[-1][0]
dists = [[d.metadata["Name"], d.version] for d in importlib.metadata.distributions()]
for d in importlib.metadata.distributions():
    for f in d.files or []: owner[os.path.normpath(str(d.locate_file(f)))] = "python:" + d.metadata["Name"]
loose = []
for root, folders, files in os.walk("/"):
    if root in ("/proc", "/sys", "/dev"): folders[:] = []; continue
    for name in files:
        path = os.path.join(root, name)
        if os.path.islink(path) or path in owner or not os.path.isfile(path): continue
        with open(path, "rb") as f: head = f.read(4)
        if head == b"\x7fELF" or head[:2] == b"#!" or os.access(path, os.X_OK): loose.append(path)
bashio = re.search(r"__BASHIO_VERSION_DESCRIBE='v([^']+)'", open("/usr/lib/bashio/const.sh").read())
print(json.dumps({"apk": packages, "python": dists, "loose": sorted(loose), "bashio": bashio and bashio[1],
                  "loaded": sorted({owner.get(p, p) for p in mapped}), "interpreter": sys.version.split()[0]}))
"""
SKARNET = "pkg:github/skarnet/{0}@v{1}"
OVERLAY = "pkg:github/just-containers/{0}@v{1}"


def loose_part(path, found):
    """(name, version, purl, CPE) of a program or library that no package owns, or None."""
    m = re.match(r"/package/[a-z]+/([a-z0-9-]+?)-(\d[\d.]*)/", path)
    if m:
        return m[1], m[2], (OVERLAY if m[1].startswith("s6-overlay") else SKARNET).format(*m.groups()), None
    if path.startswith("/usr/lib/bashio/"):
        return "bashio", found["bashio"], f"pkg:github/hassio-addons/bashio@v{found['bashio']}", None
    if re.match(r"/usr/local/(bin/je|lib/libjemalloc\.|bin/jemalloc)", path):
        return "jemalloc", None, "pkg:github/jemalloc/jemalloc", None       # the file itself does not know its version
    m = re.match(r"/usr/lib/libz\.so\.(\d[\d.]+)$", path)
    if m:                                   # left behind in the base image when its zlib package was raised
        return "zlib", m[1], f"pkg:generic/zlib@{m[1]}", f"cpe:2.3:a:zlib:zlib:{m[1]}:*:*:*:*:*:*:*"
    return None


def explained(path, found):
    """The name in the list that accounts for a file without a package; "" for our own files; None if nothing does."""
    if re.match(r"/usr/local/(bin/(python|idle|pydoc)|lib/libpython|lib/python3\.\d+/(?!site-packages/))", path):
        return "python"
    if path == "/usr/bin/tempio":
        return "github.com/home-assistant/tempio"
    if path == "/init":
        return "s6-overlay"
    if path in ("/.dockerenv", "/etc/s6-overlay/s6-rc.d/updater/run") or path.startswith("/opt/app/"):
        return ""
    part = loose_part(path, found)
    return part and part[0]


def normal(name):
    return re.sub(r"[-_.]+", "-", name).lower()


def compare_image(doc, found, pins):
    listed = {}
    for c in doc["components"]:
        listed.setdefault((c.get("purl", "").split("/")[0], normal(c["name"])), set()).add(c.get("version"))
    names = {c["name"] for c in doc["components"]}
    for name, version in found["apk"]:
        need(version in listed.get(("pkg:apk", normal(name)), ()), f"Alpine package {name} {version} is not on the list")
    for name, version in found["python"]:
        need(version in listed.get(("pkg:pypi", normal(name)), ()), f"Python package {name} {version} is not on the list")
    installed = {normal(name): version for name, version in found["python"]}
    for name, version in pins.items():
        need(installed.get(name) == version, f"requirements.txt pins {name} {version}, the image has {installed.get(name)}")
    for path in found["loose"]:
        name = explained(path, found)
        need(name is not None, f"{path} is a program or library that belongs to no known part")
        need(name == "" or name in names, f"{path} is in the image, and the list does not name {name}")


def image(args):
    found = json.loads(run("docker", "run", "--rm", "-i", "--network", "none", "--entrypoint", "python3", args.image, "-I", "-",
                           input=INVENTORY.encode()))
    archive, raw = WORK / f"image-{args.arch}.tar", WORK / f"syft-{args.arch}.json"
    try:
        run("docker", "save", args.image, "-o", archive)
        run(program("syft"), "scan", f"docker-archive:{archive}", "-q", "-o", f"cyclonedx-json@{SPEC}={raw}",
            env={**os.environ, "SYFT_CHECK_FOR_APP_UPDATE": "false"})
    finally:
        archive.unlink(missing_ok=True)
    doc = json.loads(raw.read_text())
    pins = {normal(m[1]): m[2] for m in re.finditer(r"^([\w.-]+)==([^\s\\]+)",
            (ROOT / "host/gateway_firmware/requirements.txt").read_text(), re.M)}
    base = re.search(r"FROM (ghcr\.io/home-assistant/base-python):([\w.-]+)@(sha256:[0-9a-f]{64})",
                     pathlib.Path(args.build_log).read_text())
    need(base, "the build log does not say which base image was used")

    keep = []
    for c in doc["components"]:
        # Single files are covered by their packages. "Simple Launcher" is six Windows programs inside pip.
        if c["type"] == "file" or c["name"] == "Simple Launcher":
            continue
        kind = c.get("purl", "").split("/")[0]
        if kind in ("pkg:pypi", "pkg:apk"):
            c.pop("cpe", None)              # made up by the scanner from the author's name; the purl is exact
        c["properties"] = [p for p in c.get("properties", []) if p["name"] in ("syft:package:type", "syft:location:0:path") or
                           p["name"] == "syft:cpe23" and kind == "pkg:generic"]
        pinned = kind == "pkg:pypi" and normal(c["name"]) in pins
        c["properties"].append(prop("origin", "requirements.txt" if pinned else "base image"))
        if c["name"] in found["loaded"] or "python:" + c["name"] in found["loaded"] or \
                kind == "pkg:generic" and c["name"] == "python":
            c["properties"].append(prop("loaded", "true"))
        keep.append(c)
    extra = {}
    for path in found["loose"]:
        part = loose_part(path, found)
        if part:
            extra.setdefault(part[:2], (part, path))
    for (name, version), (part, path) in sorted(extra.items(), key=lambda item: item[0][0]):
        c = {"type": "library", "bom-ref": f"{name}@{version or 'unknown'}", "name": name, "version": version, "purl": part[2],
             "cpe": part[3], "properties": [{"name": "syft:location:0:path", "value": path}, prop("origin", "base image")]}
        if not version:
            c["properties"].append(prop("version", "unknown: the file does not say"))
        keep.append({k: v for k, v in c.items() if v})
    keep.append({"type": "container", "bom-ref": "BASE-IMAGE", "name": base[1], "version": base[2],
                 "purl": f"pkg:oci/base-python@{urllib.parse.quote(base[3], safe='')}?repository_url={base[1]}&tag={base[2]}",
                 "properties": [prop("origin", "base image")]})
    doc["components"] = keep

    commit = git("rev-parse", "HEAD")
    version = re.search(r'^version: "([^"]+)"', (ROOT / "host/gateway_firmware/config.yaml").read_text(), re.M)[1]
    doc["metadata"]["component"] = {
        "type": "container", "bom-ref": "UPDATE-APP", "name": "esphazigbeegw update app", "version": version,
        "purl": f"{OWN_PURL}@{commit}#host/gateway_firmware", "licenses": licence("AGPL-3.0-or-later"),
        "description": f"Image for {args.arch}, as built on the day in the timestamp. Home Assistant builds its own copy."}
    doc["metadata"].pop("properties", None)
    refs = set(by_ref(doc))
    edges = {d["ref"]: {r for r in d.get("dependsOn", []) if r in refs} for d in doc.get("dependencies", []) if d["ref"] in refs}
    edges["UPDATE-APP"] = {"BASE-IMAGE"} | {c["bom-ref"] for c in keep if prop("origin", "requirements.txt") in c["properties"]}
    edges["BASE-IMAGE"] = {c["bom-ref"] for c in keep if prop("origin", "base image") in c["properties"]} - {"BASE-IMAGE"}
    doc["dependencies"] = [{"ref": ref, "dependsOn": sorted(on)} for ref, on in sorted(edges.items())]

    compare_image(doc, found, pins)
    wanted = {("pkg:apk", normal(n)) for n, _ in found["apk"]} | {("pkg:pypi", normal(n)) for n, _ in found["python"]}
    named = {explained(p, found) for p in found["loose"]} - {""}
    # A name that is there twice (zlib as a package and as a file left behind) cannot be missed when one of them goes.
    names = [c["name"] for c in keep]
    prove(doc, lambda robbed: compare_image(robbed, found, pins),
          [c["bom-ref"] for c in keep if (c.get("purl", "").split("/")[0], normal(c["name"])) in wanted or
           c["name"] in named and names.count(c["name"]) == 1])
    write(doc, args.out)


# ---- without a build --------------------------------------------------------------------------------------

def self_test():
    wrong = []

    def expect(what, got, want):
        if got != want:
            wrong.append(f"{what}: {got!r}, expected {want!r}")

    def refused(what, call):
        try:
            call()
        except Incomplete:
            return
        wrong.append(f"{what}: not refused")

    build = Build.__new__(Build)
    build.folder, build.loader = pathlib.Path("/x/build"), False
    build.about = {"idf_path": "/x/idf", "c_compiler": "/x/tool/bin/gcc", "build_component_info": {}}
    for text, want in (("esp-idf/zb_phy/libzb_phy.a", "COMPONENT-zb-phy"),
                       ("esp-idf/mbedtls/mbedtls/tf-psa-crypto/core/libtfpsacrypto.a", "SUBPACKAGE-mbedtls-mbedtls-tf-psa-crypto"),
                       ("esp-idf/mbedtls/mbedtls/library/libmbedtls.a", "SUBMODULE-mbedtls-mbedtls"),
                       ("/x/idf/components/esp_phy/lib/esp32s3/libphy.a", "SUBMODULE-esp-phy-lib"),
                       ("/x/tool/bin/../lib/libgcc.a", "GCC-RUNTIME")):
        expect(text, archive_part(build, text)[0], want)
    for text in ("/elsewhere/libnew.a", "/x/tool/lib/libnew.a", "esp-idf/zb_phy/vendor/libnew.a"):
        refused(text, lambda text=text: archive_part(build, text))
    expect("driver source", source_part(build, DRIVER / "components/esp_sdr/src/esp_sdr.c"), "COMPONENT-esp-sdr")
    expect("own source", source_part(build, ROOT / "firmware/components/zb_mac/src/x.c"), "COMPONENT-zb-mac")
    expect("own source, ESP32", source_part(build, ROOT / "firmware/components_esp32/sdr_radio/src/x.c"), "COMPONENT-sdr-radio")
    expect("own program, ESP32", source_part(build, ROOT / "firmware/rcp_esp32/main/main.c"), "COMPONENT-main")
    refused("unknown driver source", lambda: source_part(build, DRIVER / "third_party/srsran/x.c"))
    refused("unknown vendored source", lambda: source_part(build, ROOT / "third_party/new/x.c"))
    refused("source from elsewhere", lambda: source_part(build, pathlib.Path("/elsewhere/x.c")))

    found = {"apk": [["musl", "1.2"]], "python": [["paho-mqtt", "2.1.0"]], "bashio": "0.20.0",
             "loose": ["/package/admin/s6-2.15.1.0/command/s6-svc", "/opt/app/x.py", "/usr/local/bin/python3.14"]}
    parts = [("musl", "1.2", "pkg:apk/alpine/musl@1.2"), ("paho-mqtt", "2.1.0", "pkg:pypi/paho-mqtt@2.1.0"),
             ("s6", "2.15.1.0", "pkg:github/skarnet/s6@v2.15.1.0"), ("python", "3.14", "pkg:generic/python@3.14")]
    doc = {"components": [{"bom-ref": n, "type": "library", "name": n, "version": v, "purl": p} for n, v, p in parts]}
    compare_image(doc, found, {"paho-mqtt": "2.1.0"})
    for n, _, _ in parts:
        short = {"components": [c for c in doc["components"] if c["name"] != n]}
        refused(f"image without {n}", lambda short=short: compare_image(short, found, {}))
    refused("another version than the pin", lambda: compare_image(doc, found, {"paho-mqtt": "2.0.0"}))
    for path in ("/usr/bin/new", "/usr/local/lib/python3.14/site-packages/new.so", "/usr/lib/libnew.so.1"):
        refused(path, lambda path=path: compare_image(doc, {**found, "loose": [path]}, {}))
    for line in wrong:
        print(f"sbom.py self-test: {line}", file=sys.stderr)
    print(f"sbom.py self-test: {len(wrong)} wrong")
    return 1 if wrong else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--self-test", action="store_true")
    commands = parser.add_subparsers(dest="command")
    sub = commands.add_parser("firmware")
    sub.add_argument("--build-dir", required=True)
    sub.add_argument("--out", required=True)
    sub = commands.add_parser("image")
    for name in ("--image", "--arch", "--build-log", "--out"):
        sub.add_argument(name, required=True)
    sub = commands.add_parser("validate")
    sub.add_argument("files", nargs="+")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    WORK.mkdir(parents=True, exist_ok=True)
    try:
        if args.command == "firmware":
            firmware(args)
        elif args.command == "image":
            image(args)
        elif args.command == "validate":
            for path in args.files:
                validate(path)
        else:
            parser.error("give firmware, image, validate or --self-test")
    except Incomplete as problem:
        sys.exit(f"bill of materials refused: {problem}")
    except subprocess.CalledProcessError as problem:
        sys.exit(f"bill of materials: {' '.join(map(str, problem.cmd[:3]))} ... failed with {problem.returncode}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
