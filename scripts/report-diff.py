#!/usr/bin/env python3
"""Compare two runs of the libuvc suites, as Markdown: what a pull request changes against main.

usage: report-diff.py BASE HEAD [--base-label TEXT]
  BASE, HEAD  directories with one subdirectory per suite (the CI report-* artifacts), each holding
              the results.tsv that scripts/libuvc-test.sh (LIBUVC_TEST_RESULTS) and
              scripts/gcov-summary.py (--results) write. Suites match by subdirectory name.
  --base-label TEXT  how to name BASE in the output (default "the base")

Prints the changes: cases added, removed or with another outcome, cases still failing, and
coverage numbers that moved. When the two runs tested different libuvc commits, says so first, with
the libuvc commits between them (from the GitHub API through `gh`, when it can), as the changes may
then be libuvc's rather than the pull request's.
"""
import json, os, subprocess, sys


def arg(flag, default=None):
    return sys.argv[sys.argv.index(flag) + 1] if flag in sys.argv else default


def load(path):
    """{"name", "repo", "sha", "desc", "cases": {name: (verdict, status)}, "coverage": {(file, metric): (cov, total)}}"""
    r = {"name": "", "repo": "", "sha": "", "desc": "", "cases": {}, "coverage": {}}
    with open(path) as f:
        for line in f:
            rec = line.rstrip("\n").split("\t")
            if rec[0] == "suite":
                r["name"] = rec[1]
            elif rec[0] == "libuvc":
                r["repo"], r["sha"], r["desc"] = rec[1:4]
            elif rec[0] == "case":
                r["cases"][rec[1]] = (rec[2], rec[3])
            elif rec[0] == "coverage":
                r["coverage"][(rec[1], rec[2])] = (int(rec[3]), int(rec[4]))
    return r


def suites(top):
    out = {}
    for d in sorted(os.listdir(top)):
        p = os.path.join(top, d, "results.tsv")
        if os.path.isfile(p):
            out[d] = load(p)
    return out


def outcome(v):
    verdict, status = v
    return f"FAIL, exit status {status}" if verdict == "FAIL" else verdict


def pct(c, t):
    return f"{100 * c / max(t, 1):.1f}%"


def github_repo(url):
    for prefix in ("https://github.com/", "git@github.com:"):
        if url.startswith(prefix):
            return url[len(prefix):].removesuffix(".git").rstrip("/")
    return None


def libuvc_moved(base, head):
    """Markdown lines on how libuvc differs between the runs."""
    old, new = base["sha"], head["sha"]
    if base["repo"] != head["repo"]:
        return [f"> [!WARNING]",
                f"> **Another libuvc.** {base_label} tested {base['desc']}; this run tests {head['desc']}.",
                "> The changes below may come from libuvc, not from this pull request."]
    repo = github_repo(head["repo"])
    link = f"https://github.com/{repo}/compare/{old}...{new}" if repo else None
    lines = [f"> [!WARNING]"]
    commits, status = None, None
    if repo:
        try:
            out = subprocess.run(["gh", "api", f"repos/{repo}/compare/{old}...{new}"],
                                 capture_output=True, text=True, timeout=60, check=True).stdout
            cmp = json.loads(out)
            status, commits = cmp["status"], cmp["commits"]
        except (OSError, subprocess.SubprocessError, ValueError, KeyError):
            pass
    what = {"ahead": "moved forward", "behind": "moved back", "diverged": "changed"}.get(status, "changed")
    span = f"[`{old[:12]}...{new[:12]}`]({link})" if link else f"`{old[:12]}` → `{new[:12]}`"
    lines.append(f"> **libuvc {what} since {base_label}**: {span}. The changes below may come from "
                 "libuvc, not from this pull request.")
    if commits:
        lines.append(">")
        n = len(commits)
        lines.append(f"> {n} new libuvc commit{'s' if n != 1 else ''}:" if status == "ahead"
                     else f"> {n} libuvc commit{'s' if n != 1 else ''} between them:")
        for c in commits[-20:]:
            subject = c["commit"]["message"].splitlines()[0]
            lines.append(f"> - [`{c['sha'][:12]}`]({c['html_url']}) {subject}")
        if n > 20:
            lines.append(f"> - ... and {n - 20} earlier")
    return lines


def diff_suite(base, head):
    """Markdown lines: the changes in one suite."""
    out = []
    bc, hc = base["cases"], head["cases"]
    added = [n for n in hc if n not in bc]
    removed = [n for n in bc if n not in hc]
    changed = [n for n in hc if n in bc and hc[n] != bc[n]]
    for n in added:
        out.append(f"- new case `{n}`: {outcome(hc[n])}")
    for n in removed:
        out.append(f"- removed case `{n}` (was {outcome(bc[n])})")
    for n in changed:
        out.append(f"- `{n}`: {outcome(bc[n])} → **{outcome(hc[n])}**")
    still = [n for n in hc if n in bc and hc[n][0] == "FAIL" and bc[n][0] == "FAIL"]
    if still:
        out.append(f"- still failing, as in {base_label}: " + "; ".join(f"`{n}` ({outcome(hc[n])})" for n in still))

    bv, hv = base["coverage"], head["coverage"]
    if hv or bv:
        metrics = list(dict.fromkeys(m for _, m in [*hv, *bv]))
        files = sorted({f for f, _ in [*hv, *bv]})
        rows = []
        for f in files:
            cells, moved = [], False
            for m in metrics:
                b, h = bv.get((f, m), (0, 0)), hv.get((f, m), (0, 0))
                if b == h:
                    cells.append(f"{pct(*h)}")
                else:
                    moved = True
                    d = h[0] - b[0]
                    cells.append(f"{pct(*b)} → **{pct(*h)}** ({d:+d} of {h[1]})")
            if moved:
                rows.append(f"| `{f}` | " + " | ".join(cells) + " |")
        if rows:
            out.append("- coverage:")
            out.append("")
            out.append("  | file | " + " | ".join(metrics) + " |")
            out.append("  |---|" + "---:|" * len(metrics))
            out += ["  " + r for r in rows]
    return out


base_label = arg("--base-label", "the base")
base, head = suites(sys.argv[1]), suites(sys.argv[2])
lines = []
# The suites of one run test the same libuvc: one warning, from the first suite that differs.
moved = [k for k in head if k in base and (base[k]["repo"], base[k]["sha"]) != (head[k]["repo"], head[k]["sha"])]
if moved:
    lines += libuvc_moved(base[moved[0]], head[moved[0]]) + [""]
else:
    sha = next((h["sha"] for h in head.values() if h["sha"]), "")
    if sha:
        lines += [f"Same libuvc commit as {base_label}: `{sha[:12]}`.", ""]
for k, h in head.items():
    title = f"libuvc suite ({h['name']})" if h["name"] else "libuvc suite"
    if k not in base:
        lines += [f"**{title}**: not in {base_label}, nothing to compare.", ""]
        continue
    changes = diff_suite(base[k], h)
    if changes:
        lines += [f"**{title}**:", ""] + changes + [""]
    else:
        n = len(h["cases"])
        lines += [f"**{title}**: no changes ({n} case{'s' if n != 1 else ''}).", ""]
for k, b in base.items():
    if k not in head:
        lines += [f"**libuvc suite ({b['name'] or k})**: no results in this run (it ran in {base_label}).", ""]
print("\n".join(lines).rstrip())
