#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Known vulnerabilities in the parts that the bills of materials name.

    scripts/ci/sbom/scan.py [--report-only] [--release DIR] [--summary FILE] LIST...
    scripts/ci/sbom/scan.py --self-test

LIST...        lists made by sbom.py from the present source
--release DIR  the files of the latest release: its *.cdx.json, or its manifest if it was made before there were lists
--report-only  findings do not fail; for pull requests

grype (downloads.txt) compares the lists with its database, which is fetched anew each day and covers the NVD, GitHub's
advisories, Alpine and Go. Before the result counts, it has to report every part of old-parts.cdx.json.

What needs action, and fails:   any finding in the firmware; any in a package that requirements.txt pins; and in the base image of
                                the update app, high, critical and unrated ones in what the program loads.
What is only reported:          the rest of the base image, which is Home Assistant's to correct.
What is left out:               findings that the list itself calls not applicable (Espressif's own statements), and those in
                                reviewed.json, for the version and until the date given there.
Exit status: 0 nothing to do, 1 something to do, 2 the check itself does not work.
"""
import argparse
import datetime
import json
import os
import pathlib
import subprocess
import sys

import sbom

SEVERITIES = ["Critical", "High", "Unknown", "Medium", "Low", "Negligible"]
SETTLED = ("not_affected", "false_positive", "resolved", "resolved_with_pedigree")


def grype(*args):
    env = {**os.environ, "GRYPE_DB_CACHE_DIR": str(sbom.WORK / "grype-db"), "GRYPE_CHECK_FOR_APP_UPDATE": "false"}
    return sbom.run(sbom.program("grype"), *args, env=env)


def matches(path):
    """[(part, version, purl, all names of the vulnerability, severity, corrected in, link)]"""
    out = {}
    for m in json.loads(grype(f"sbom:{path}", "-q", "-o", "json"))["matches"]:
        part, v = m["artifact"], m["vulnerability"]
        ids = {v["id"], *(r["id"] for r in m.get("relatedVulnerabilities", []))}
        name = min(ids, key=lambda i: (not i.startswith("CVE-"), i))
        out[part["name"], part["version"], name] = (part["name"], part["version"], part.get("purl", ""), ids,
                                                     v.get("severity") or "Unknown",
                                                     ", ".join(v.get("fix", {}).get("versions", [])), v.get("dataSource", ""))
    return [(name, *rest) for (_, _, name), rest in sorted(out.items())]


def reviews(today):
    out = json.loads((sbom.HERE / "reviewed.json").read_text())
    for entry in out:
        sbom.need(set(entry) == {"id", "part", "version", "until", "reason"} and entry["reason"].strip(),
                  f"reviewed.json: an entry needs id, part, version, until and reason: {entry}")
        entry["valid"] = datetime.date.fromisoformat(entry["until"]) >= today
    return out


def sort_out(doc, found, reviewed, released=False):
    """({"act", "report", "settled"}: findings)"""
    parts = {}
    for c in sbom.everything(doc):
        parts.setdefault((c["name"], c.get("version", "")), c)
    said = {(v["id"], a["ref"]) for v in doc.get("vulnerabilities", [])
            if v.get("analysis", {}).get("state") in SETTLED for a in v.get("affects", [])}
    out = {"act": [], "report": [], "settled": []}
    for finding in found:
        _, name, version, _, ids, severity, _, _ = finding
        part = parts.get((name, version), {})
        properties = part.get("properties", [])
        if any((i, part.get("bom-ref")) in said for i in ids) or \
                any(r["valid"] and r["id"] in ids and (r["part"], r["version"]) == (name, version) for r in reviewed):
            kind = "settled"
        elif sbom.prop("origin", "base image") not in properties:
            kind = "act"                    # the firmware, a pinned package, or a part that cannot be placed
        elif sbom.prop("loaded", "true") in properties and severity in SEVERITIES[:3] and not released:
            kind = "act"
        else:
            kind = "report"
        out[kind].append(finding)
    return out


def table(found):
    lines = ["| Part | Version | Vulnerability | Severity | Corrected in |", "|---|---|---|---|---|"]
    for ident, name, version, _, _, severity, fixed, link in sorted(found, key=lambda f: (SEVERITIES.index(f[5]) if f[5] in SEVERITIES
                                                                                          else 2, f[1], f[0])):
        lines.append(f"| {name} | {version} | [{ident}]({link}) | {severity} | {fixed or '-'} |")
    return "\n".join(lines)


def prove():
    """The scanner must find something in every part of the list of old parts."""
    old = sbom.HERE / "old-parts.cdx.json"
    doc = json.loads(old.read_text())
    seen = {f[1] for f in sort_out(doc, matches(old), [])["act"]}
    missed = {c["name"] for c in doc["components"]} - seen
    sbom.need(not missed, f"the scanner finds nothing in old versions of {', '.join(sorted(missed))}: its result means nothing")
    return f"Test with deliberately old parts: all {len(seen)} reported ({', '.join(sorted(seen))})."


def without_list(manifest, lists):
    """A release made before there were lists: is it built from the same foreign parts as the present source?"""
    source, versions = json.loads(manifest.read_text())["source"], {}
    for path in lists:
        for c in json.loads(path.read_text())["components"]:
            versions[c["bom-ref"]] = c.get("version")
    sbom.need(source["esp_idf"].lstrip("v") == versions.get("FRAMEWORK-esp-idf") and
              source["nomodem_commit"] == versions.get("COMPONENT-esp-sdr"),
              "the latest release has no list, and other versions of ESP-IDF or the radio driver than main: it cannot be checked")
    return (f"The release has no list. By its manifest it has the ESP-IDF ({source['esp_idf']}) and the radio driver of the present "
            "source, so the result for the firmware above holds for it too.")


def self_test():
    """The rules of sort_out(), without the scanner."""
    base, loaded = sbom.prop("origin", "base image"), sbom.prop("loaded", "true")
    doc = {"components": [{"bom-ref": n, "name": n, "version": "1", "properties": p} for n, p in
                          (("own", []), ("pin", [sbom.prop("origin", "requirements.txt")]), ("base", [base]), ("used", [base, loaded]))],
           "vulnerabilities": [{"id": "CVE-1", "analysis": {"state": "not_affected"}, "affects": [{"ref": "own"}]},
                               {"id": "CVE-2", "analysis": {"state": "exploitable"}, "affects": [{"ref": "own"}]}]}
    valid = {"id": "CVE-9", "part": "own", "version": "1", "valid": True}
    cases = [("own", "Low", "CVE-3", [], False, "act"), ("own", "Low", "CVE-1", [], False, "settled"),
             ("own", "Low", "CVE-2", [], False, "act"), ("pin", "Low", "CVE-1", [], False, "act"),
             ("base", "Critical", "CVE-3", [], False, "report"), ("used", "High", "CVE-3", [], False, "act"),
             ("used", "Unknown", "CVE-3", [], False, "act"), ("used", "Medium", "CVE-3", [], False, "report"),
             ("used", "High", "CVE-3", [], True, "report"), ("own", "High", "CVE-9", [valid], False, "settled"),
             ("own", "High", "CVE-9", [{**valid, "valid": False}], False, "act"),
             ("own", "High", "CVE-9", [{**valid, "version": "0"}], False, "act"),
             ("nobody", "Low", "CVE-3", [], False, "act")]
    wrong = 0
    for name, severity, ident, reviewed, released, want in cases:
        result = sort_out(doc, [(ident, name, "1", "", {ident}, severity, "", "")], reviewed, released)
        if not result[want]:
            print(f"scan.py self-test: {ident} in {name}, {severity}: not {want}", file=sys.stderr)
            wrong += 1
    reviews(datetime.date.today())
    print(f"scan.py self-test: {len(cases)} cases, {wrong} wrong")
    return 1 if wrong else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--report-only", action="store_true")
    parser.add_argument("--release", type=pathlib.Path)
    parser.add_argument("--summary", type=pathlib.Path)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("lists", nargs="*", type=pathlib.Path)
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.lists:
        parser.error("no list given")
    sbom.WORK.mkdir(parents=True, exist_ok=True)
    today = datetime.datetime.now(datetime.timezone.utc).date()
    text, todo = ["### Known vulnerabilities", ""], 0
    try:
        grype("db", "update", "-q")
        reviewed = reviews(today)
        text += [prove(), "Database of " + json.loads(grype("db", "status", "-o", "json"))["built"] + ".", ""]
        released = sorted(args.release.glob("*.cdx.json")) if args.release else []
        for path in [*args.lists, *released]:
            doc = json.loads(path.read_text())
            result = sort_out(doc, matches(path), reviewed, path in released)
            about = doc["metadata"]["component"]
            todo += len(result["act"])
            text += [f"#### {'Release: ' if path in released else ''}{path.name}", "",
                     f"{about['name']} {about['version']}: **{len(result['act'])} to act on**, {len(result['report'])} in the rest of "
                     f"the base image, {len(result['settled'])} settled.", ""]
            if result["act"]:
                text += [table(result["act"]), ""]
            for kind, title in (("report", "In the rest of the base image"), ("settled", "Settled: does not apply")):
                if result[kind]:
                    text += [f"<details><summary>{title}</summary>", "", table(result[kind]), "", "</details>", ""]
        if args.release and not released:
            text += [without_list(args.release / "esphazigbeegw-manifest.json", args.lists), ""]
        text += [f"Review of {r['id']} in {r['part']} {r['version']} ended on {r['until']}." for r in reviewed if not r["valid"]]
        status = 1 if todo else 0
    except (sbom.Incomplete, subprocess.CalledProcessError, OSError, KeyError, ValueError) as problem:
        text += ["", f"**The check does not work:** {problem}"]
        status = 2
    text = "\n".join(text) + "\n"
    print(text)
    if args.summary:
        with open(args.summary, "a", encoding="utf-8") as f:
            f.write(text)
    if status == 1:
        print(f"{todo} finding(s) to act on: docs/VULNERABILITIES.md says how", file=sys.stderr)
        return 0 if args.report_only else 1
    return status


if __name__ == "__main__":
    sys.exit(main())
