#!/usr/bin/env python3
# Turns the output of one demo act (demo/run.sh) into a few plain lines.
#
#   narrate.py paictl|openolt|voltha <log>
#   narrate.py conformance <report.json>
import json
import re
import sys
import textwrap


def say(*lines):
    for line in lines:
        print(f"   {line}")


def paictl(text):
    m = re.search(r"^SUMMARY (\{.*\})$", text, re.M)
    if not m:
        sys.exit("no SUMMARY line in the paictl output")
    s = json.loads(m.group(1))
    say(f"discovered {s['discovered']}/{s['expected']}, activated {s['activated']} "
        f"(activation p50 {s['activation_p50']}, p99 {s['activation_p99']}), "
        f"MIB uploaded {s['mib_uploaded']}, {s['flows']} flows, in {s['total_ms'] / 1000:.1f} s")
    f = s.get("fault_test")
    if f:
        los, dg = f["los"], f["dying_gasp"]
        say(f"LOS on {los['onu']}: raised, cleared and back in O5 after {los['recovery_ms']} ms",
            f"power-off of {dg['onu']}: dying gasp then LOS, re-activated on power-on")
        if "deactivation_failure" in f:
            say("an ONU ignoring Deactivate_ONU-ID raised DF, cleared once it obeyed")
    p = s.get("protection_test")
    if p:
        cut, rev = p["working_cut"], p["revert"]
        say(f"feeder cut: {cut['back_in_o5']}/{p['onus']} ONUs on the protect port in {cut['switch_ms']} ms, "
            f"{cut['los']} LOS; revert in {rev['switch_ms']} ms")
    w = s.get("warm_restart_test")
    if w:
        say(f"warm restart: driver reopened in {w['reopen_ms']} ms, {w['replayed']} ONUs replayed with "
            f"the same object IDs ({w['same_ids']}), {w['still_o5']} still in O5, "
            f"{w['events_after_restart']} state changes")
    if not s["passed"]:
        sys.exit(f"failures: {s['failures']}")


def lines_matching(text, pattern):
    for line in text.splitlines():
        if re.search(pattern, line):
            say(line.strip())


def openolt(text):
    lines_matching(text, r"(ONUs in [0-9.]+ s|^OMCI retries|e2e passed)")


def voltha(text):
    lines_matching(text, r"(OLTs active, |logical devices:|subscribers provisioned|subscribers removed|"
                         r"host path:|LOS: |e2e passed)")


def conformance(path):
    with open(path) as f:
        r = json.load(f)
    d = r["driver"]
    say(f"{d.get('vendor', '')} {d.get('model', '')}, driver {d.get('name', '')} {d.get('version', '')}, "
        f"PAI API {r['claim']['api_version']}")
    order = ["core", "alarms", "flow", "protection", "twdm", "host-path", "multicast", "warm-restart", "multi-olt"]
    for name in sorted(r["tiers"], key=lambda n: order.index(n) if n in order else len(order)):
        t = r["tiers"][name]
        note = f"{t['passed']} passed, {t['failed']} failed, {t['skipped']} skipped"
        say(f"{name:13} {t['verdict']:10} {note}")
    skipped = [x["name"] for t in r["tiers"].values() for x in t["tests"] if x["status"] == "skipped"]
    if skipped:
        say("skipped, for stimuli the simulator's HTTP interface cannot apply (attenuator,",
            "rogue transmitter, ONU ignoring Deactivate_ONU-ID, feeder switch, second OLT);",
            "vpai's own fixture applies them in the in-tree run (ctest -L conformance):",
            *textwrap.wrap(", ".join(sorted(skipped)), 76))


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: narrate.py paictl|openolt|voltha <log> | conformance <report.json>")
    act, path = sys.argv[1], sys.argv[2]
    if act == "conformance":
        conformance(path)
        return
    with open(path, errors="replace") as f:
        text = f.read()
    {"paictl": paictl, "openolt": openolt, "voltha": voltha}[act](text)


if __name__ == "__main__":
    main()
