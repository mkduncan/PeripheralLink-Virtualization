#!/usr/bin/env python3
"""
Find a successful FULL GitHub Actions workflow run whose commit shares the
exact git tree SHA (`git rev-parse <sha>^{tree}`) of the target commit.

Used by:
- `.github/workflows/ci.yml`, `linux-guest-rig.yml`, `windows-driver-rig.yml`,
  and `windows-guest-rig.yml` on `push` to `main` so merging an up-to-date PR
  that just passed does not test the exact same tree twice.
- `.github/workflows/release.yml` so a tag/dry-run accepts either an
  exact-commit or same-tree green full run for each workflow.

Stdlib-only and Python 3.9+ compatible.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path
from typing import Callable

RECORDED_TREE_RE = re.compile(r"\[tree=([0-9a-f]{40})\]")
PR_EVENTS = frozenset({"pull_request", "pull_request_target"})


def extract_recorded_trees(jobs: list[dict]) -> set[str]:
    trees: set[str] = set()
    for j in jobs:
        if j.get("conclusion") != "success":
            continue
        for m in RECORDED_TREE_RE.finditer(str(j.get("name") or "")):
            trees.add(m.group(1))
    return trees


def _gh_api_json(endpoint: str) -> dict:
    out = subprocess.check_output(["gh", "api", endpoint], text=True)
    return json.loads(out)


def _git_tree_sha_local(commit_sha: str) -> str:
    p = subprocess.run(
        ["git", "rev-parse", f"{commit_sha}^{{tree}}"],
        capture_output=True,
        text=True,
    )
    if p.returncode == 0:
        return p.stdout.strip()
    return ""


def _resolve_tree_sha(repo: str, commit_sha: str) -> str:
    local = _git_tree_sha_local(commit_sha)
    if local:
        return local
    try:
        data = _gh_api_json(f"repos/{repo}/commits/{commit_sha}")
        commit_obj = data.get("commit") or {}
        return str(
            (commit_obj.get("tree") or {}).get("sha")
            or (data.get("tree") or {}).get("sha")
            or ""
        )
    except Exception:
        return ""


def _jobs_satisfy_full_suite(
    jobs: list[dict],
    required_substrings: tuple[str, ...],
    min_jobs: int,
    allow_skipped_substrings: tuple[str, ...] = (),
) -> bool:
    if len(jobs) < min_jobs:
        return False
    for j in jobs:
        name = str(j.get("name") or "")
        conc = j.get("conclusion")
        if conc == "success":
            continue
        if conc == "skipped" and any(s in name for s in allow_skipped_substrings):
            continue
        return False
    success_names = [str(j.get("name") or "") for j in jobs if j.get("conclusion") == "success"]
    for req in required_substrings:
        if not any(req in nm for nm in success_names):
            return False
    return True


def find_same_tree_run(
    repo: str,
    target_commit: str,
    *,
    workflow: str = "ci.yml",
    current_run_id: str = "",
    required_substrings: tuple[str, ...] = (),
    min_jobs: int = 1,
    allow_skipped_substrings: tuple[str, ...] = (),
    max_pages: int = 5,
    tree_fetcher: Callable[[str, str], str] = _resolve_tree_sha,
    exact_runs_fetcher: Callable[[str, str, str], list[dict]] | None = None,
    runs_fetcher: Callable[[str, str], list[dict]] | None = None,
    page_fetcher: Callable[[str, str, int], list[dict]] | None = None,
    jobs_fetcher: Callable[[str, int], list[dict]] | None = None,
) -> tuple[dict | None, str]:
    target_tree = tree_fetcher(repo, target_commit)
    if not target_tree:
        return None, ""

    use_default_exact = exact_runs_fetcher is None and runs_fetcher is None
    if exact_runs_fetcher is None and use_default_exact:
        exact_runs_fetcher = lambda r, wf, sha: list(
            _gh_api_json(
                f"repos/{r}/actions/workflows/{wf}/runs?head_sha={sha}&status=completed&per_page=30"
            ).get("workflow_runs", [])
        )
    if page_fetcher is None and runs_fetcher is None:
        page_fetcher = lambda r, wf, page: list(
            _gh_api_json(
                f"repos/{r}/actions/workflows/{wf}/runs?status=success&per_page=100&page={page}"
            ).get("workflow_runs", [])
        )
    if jobs_fetcher is None:
        jobs_fetcher = lambda r, rid: list(
            _gh_api_json(f"repos/{r}/actions/runs/{rid}/jobs?per_page=100").get("jobs", [])
        )

    tree_cache: dict[str, str] = {target_commit: target_tree}
    seen_ids: set[str] = set()

    def _check_runs(batch: list[dict]) -> dict | None:
        for run in batch:
            rid = str(run.get("id") or "")
            if not rid or rid in seen_ids or (current_run_id and rid == str(current_run_id)):
                continue
            seen_ids.add(rid)
            if run.get("conclusion") != "success":
                continue
            head_sha = str(run.get("head_sha") or "")
            if not head_sha:
                continue
            event = str(run.get("event") or "")
            if event in PR_EVENTS:
                # A fork may edit the workflow and name its jobs as it likes, so only this repository's branches count.
                if str((run.get("head_repository") or {}).get("full_name") or "").lower() != repo.lower():
                    continue
                jobs = jobs_fetcher(repo, int(rid))
                recorded = extract_recorded_trees(jobs)
                if recorded != {target_tree}:
                    continue
                if not _jobs_satisfy_full_suite(jobs, required_substrings, min_jobs, allow_skipped_substrings):
                    continue
            else:
                if head_sha not in tree_cache:
                    tree_cache[head_sha] = tree_fetcher(repo, head_sha)
                if tree_cache[head_sha] != target_tree:
                    continue
                jobs = jobs_fetcher(repo, int(rid))
                recorded = extract_recorded_trees(jobs)
                if recorded and recorded != {target_tree}:
                    continue
                if not _jobs_satisfy_full_suite(jobs, required_substrings, min_jobs, allow_skipped_substrings):
                    continue
            return {
                "id": rid,
                "head_sha": head_sha,
                "html_url": str(run.get("html_url") or ""),
                "tree_sha": target_tree,
                "job_count": len(jobs),
                "event": event,
            }
        return None

    if exact_runs_fetcher is not None:
        exact_runs = exact_runs_fetcher(repo, workflow, target_commit)
        # The run on the commit itself that started last decides: an older or same-tree success does not hide its
        # failure. A re-run keeps its ID and gets a new start time.
        own_runs = [
            r
            for r in exact_runs
            if str(r.get("event") or "") not in PR_EVENTS and str(r.get("id") or "") != str(current_run_id)
        ]
        latest = max(own_runs, key=lambda r: (str(r.get("run_started_at") or ""), int(r["id"])), default=None)
        if latest is not None and latest.get("conclusion") != "success":
            return None, target_tree
        found = _check_runs(exact_runs)
        if found is not None:
            return found, target_tree

    if runs_fetcher is not None:
        found = _check_runs(runs_fetcher(repo, workflow))
        return found, target_tree

    if page_fetcher is not None:
        for page in range(1, max_pages + 1):
            batch = page_fetcher(repo, workflow, page)
            if not batch:
                break
            found = _check_runs(batch)
            if found is not None:
                return found, target_tree
            if len(batch) < 100:
                break

    return None, target_tree


def _write_github_output(path: Path, values: dict[str, str]) -> None:
    with path.open("a", encoding="utf-8", newline="\n") as f:
        for k, v in values.items():
            f.write(f"{k}={v}\n")


def run_self_test() -> int:
    reqs = ("Windows 2025 MSVC", "Linux GCC", "Linux Clang")
    full_jobs = [
        {"name": "CI Budget Gate", "conclusion": "success"},
        {"name": "Windows 2025 MSVC Cores", "conclusion": "success"},
        {"name": "Linux GCC Driver Cores", "conclusion": "success"},
        {"name": "Linux Clang (ASan + Fatal UBSan)", "conclusion": "success"},
    ]
    draft_jobs = [
        {"name": "CI Budget Gate", "conclusion": "success"},
        {"name": "Linux GCC Driver Cores", "conclusion": "success"},
        {"name": "Windows 2025 MSVC Cores", "conclusion": "skipped"},
        {"name": "Linux Clang (ASan + Fatal UBSan)", "conclusion": "skipped"},
    ]
    missing_req = [
        {"name": "CI Budget Gate", "conclusion": "success"},
        {"name": "Windows 2025 MSVC Cores", "conclusion": "success"},
        {"name": "Linux GCC Driver Cores", "conclusion": "success"},
    ]
    trees = {
        "main_sha": "tree_aaa",
        "pr_full": "tree_aaa",
        "pr_draft": "tree_aaa",
        "other_tree": "tree_bbb",
        "self_sha": "tree_aaa",
    }
    tf = lambda _r, sha: trees.get(sha, "")

    # 1. Exact same tree + all required jobs green -> found
    m, t = find_same_tree_run(
        "o/r", "main_sha", current_run_id="999",
        required_substrings=reqs, min_jobs=3, tree_fetcher=tf,
        runs_fetcher=lambda _r, _w: [{"id": 10, "conclusion": "success", "head_sha": "pr_full", "html_url": "https://example/10"}],
        jobs_fetcher=lambda _r, _id: full_jobs,
    )
    assert m is not None and m["id"] == "10" and t == "tree_aaa", (m, t)

    # 2. Same tree + skipped draft jobs -> rejected
    m2, _ = find_same_tree_run(
        "o/r", "main_sha",
        required_substrings=reqs, min_jobs=3, tree_fetcher=tf,
        runs_fetcher=lambda _r, _w: [{"id": 11, "conclusion": "success", "head_sha": "pr_draft", "html_url": "https://example/11"}],
        jobs_fetcher=lambda _r, _id: draft_jobs,
    )
    assert m2 is None, f"expected draft run rejected, got {m2}"

    # 3. Same tree + missing required job -> rejected
    m3, _ = find_same_tree_run(
        "o/r", "main_sha",
        required_substrings=reqs, min_jobs=3, tree_fetcher=tf,
        runs_fetcher=lambda _r, _w: [{"id": 12, "conclusion": "success", "head_sha": "pr_full", "html_url": "https://example/12"}],
        jobs_fetcher=lambda _r, _id: missing_req,
    )
    assert m3 is None, f"expected missing-job run rejected, got {m3}"

    # 4. Different tree -> rejected
    m4, _ = find_same_tree_run(
        "o/r", "main_sha",
        required_substrings=reqs, min_jobs=3, tree_fetcher=tf,
        runs_fetcher=lambda _r, _w: [{"id": 13, "conclusion": "success", "head_sha": "other_tree", "html_url": "https://example/13"}],
        jobs_fetcher=lambda _r, _id: full_jobs,
    )
    assert m4 is None, f"expected different tree rejected, got {m4}"

    # 5. Same tree + current_run_id -> skipped/rejected
    m5, _ = find_same_tree_run(
        "o/r", "main_sha", current_run_id="14",
        required_substrings=reqs, min_jobs=3, tree_fetcher=tf,
        runs_fetcher=lambda _r, _w: [{"id": 14, "conclusion": "success", "head_sha": "self_sha", "html_url": "https://example/14"}],
        jobs_fetcher=lambda _r, _id: full_jobs,
    )
    assert m5 is None, f"expected current_run_id skipped, got {m5}"

    # 6. Exact-commit run found even when unrelated runs crowd out the first page
    noisy_runs = [
        {"id": 100 + i, "conclusion": "success", "head_sha": "other_tree", "html_url": f"https://example/{100 + i}"}
        for i in range(40)
    ]
    m6, _ = find_same_tree_run(
        "o/r", "main_sha",
        required_substrings=reqs, min_jobs=3, tree_fetcher=tf,
        exact_runs_fetcher=lambda _r, _w, sha: (
            [{"id": 200, "conclusion": "success", "head_sha": sha, "html_url": "https://example/200"}]
            if sha == "main_sha" else []
        ),
        runs_fetcher=lambda _r, _w: noisy_runs,
        jobs_fetcher=lambda _r, _id: full_jobs,
    )
    assert m6 is not None and m6["id"] == "200", f"expected exact-commit run 200, got {m6}"

    # 7. Same-tree run on page 2 is found and page 3 is never fetched
    pages_fetched: list[int] = []
    page1 = [
        {"id": 300 + i, "conclusion": "success", "head_sha": "other_tree", "html_url": f"https://example/{300 + i}"}
        for i in range(100)
    ]
    page2 = [
        {"id": 500, "conclusion": "success", "head_sha": "pr_full", "html_url": "https://example/500"}
    ]
    def _fake_page(_r: str, _w: str, page: int) -> list[dict]:
        pages_fetched.append(page)
        if page == 1:
            return page1
        if page == 2:
            return page2
        raise AssertionError(f"Unexpected fetch of page {page} after match on page 2")

    m7, _ = find_same_tree_run(
        "o/r", "main_sha", max_pages=5,
        required_substrings=reqs, min_jobs=3, tree_fetcher=tf,
        exact_runs_fetcher=lambda _r, _w, _s: [],
        page_fetcher=_fake_page,
        jobs_fetcher=lambda _r, _id: full_jobs,
    )
    assert m7 is not None and m7["id"] == "500" and pages_fetched == [1, 2], (m7, pages_fetched)

    # 8. Behind-base pull_request run: accepted for merge tree, rejected for PR head (even via exact_runs_fetcher)
    t_head = "1" * 40
    t_merge = "2" * 40
    pr_trees = {"pr_behind": t_head, "main_merge": t_merge}
    pr_tf = lambda _r, sha: pr_trees.get(sha, "")
    pr_merge_jobs = [
        {"name": "CI Budget Gate", "conclusion": "success"},
        {"name": "Windows 2025 MSVC Cores", "conclusion": "success"},
        {"name": f"Linux GCC Driver Cores [tree={t_merge}]", "conclusion": "success"},
        {"name": "Linux Clang (ASan + Fatal UBSan)", "conclusion": "success"},
    ]
    pr_behind_run = {
        "id": 601, "event": "pull_request", "conclusion": "success",
        "head_repository": {"full_name": "o/r"},
        "head_sha": "pr_behind", "html_url": "https://example/601",
    }
    m8_ok, _ = find_same_tree_run(
        "o/r", "main_merge",
        required_substrings=reqs, min_jobs=3, tree_fetcher=pr_tf,
        runs_fetcher=lambda _r, _w: [pr_behind_run],
        jobs_fetcher=lambda _r, _id: pr_merge_jobs,
    )
    assert m8_ok is not None and m8_ok["id"] == "601" and m8_ok["event"] == "pull_request", m8_ok
    m8_bad, _ = find_same_tree_run(
        "o/r", "pr_behind",
        required_substrings=reqs, min_jobs=3, tree_fetcher=pr_tf,
        exact_runs_fetcher=lambda _r, _w, _s: [pr_behind_run],
        page_fetcher=lambda _r, _w, _p: [],
        jobs_fetcher=lambda _r, _id: pr_merge_jobs,
    )
    assert m8_bad is None, f"expected behind-base PR run rejected for PR head, got {m8_bad}"

    # 9. pull_request run with NO [tree=...] tag rejected even when tree(head_sha) == target_tree
    pr_untagged_run = {
        "id": 602, "event": "pull_request", "conclusion": "success",
        "head_repository": {"full_name": "o/r"},
        "head_sha": "main_merge", "html_url": "https://example/602",
    }
    m9, _ = find_same_tree_run(
        "o/r", "main_merge",
        required_substrings=reqs, min_jobs=3, tree_fetcher=pr_tf,
        runs_fetcher=lambda _r, _w: [pr_untagged_run],
        jobs_fetcher=lambda _r, _id: full_jobs,
    )
    assert m9 is None, f"expected untagged PR run rejected, got {m9}"

    # 10. pull_request run where [tree=<target>] appears ONLY on skipped or failure job -> rejected
    for bad_conc in ("skipped", "failure"):
        bad_tagged_jobs = [
            {"name": "CI Budget Gate", "conclusion": "success"},
            {"name": "Windows 2025 MSVC Cores", "conclusion": "success"},
            {"name": "Linux GCC Driver Cores", "conclusion": "success"},
            {"name": "Linux Clang (ASan + Fatal UBSan)", "conclusion": "success"},
            {"name": f"Extra [tree={t_merge}]", "conclusion": bad_conc},
        ]
        m10, _ = find_same_tree_run(
            "o/r", "main_merge",
            required_substrings=reqs, min_jobs=3, allow_skipped_substrings=("Extra",),
            tree_fetcher=pr_tf,
            runs_fetcher=lambda _r, _w: [pr_behind_run],
            jobs_fetcher=lambda _r, _id, bj=bad_tagged_jobs: bj,
        )
        assert m10 is None, f"expected {bad_conc}-only tree tag rejected, got {m10}"

    # 11. pull_request run where two succeeded jobs carry conflicting [tree=...] tags -> rejected
    conflict_jobs = [
        {"name": "CI Budget Gate", "conclusion": "success"},
        {"name": f"Windows 2025 MSVC Cores [tree={t_head}]", "conclusion": "success"},
        {"name": f"Linux GCC Driver Cores [tree={t_merge}]", "conclusion": "success"},
        {"name": "Linux Clang (ASan + Fatal UBSan)", "conclusion": "success"},
    ]
    m11, _ = find_same_tree_run(
        "o/r", "main_merge",
        required_substrings=reqs, min_jobs=3, tree_fetcher=pr_tf,
        runs_fetcher=lambda _r, _w: [pr_behind_run],
        jobs_fetcher=lambda _r, _id: conflict_jobs,
    )
    assert m11 is None, f"expected conflicting tree tags rejected, got {m11}"

    # 12. A run of a fork's pull request is rejected, also when the fork has been deleted
    for fork in ({"full_name": "stranger/r"}, None):
        m12, _ = find_same_tree_run(
            "o/r", "main_merge",
            required_substrings=reqs, min_jobs=3,
            tree_fetcher=pr_tf,
            runs_fetcher=lambda _r, _w, fk=fork: [dict(pr_behind_run, head_repository=fk)],
            jobs_fetcher=lambda _r, _id: pr_merge_jobs,
        )
        assert m12 is None, f"expected the run of fork {fork} rejected, got {m12}"

    # 13. The run on the commit itself that started last decides
    def own(rid: int, conclusion: str, hour: int = 10) -> dict:
        return {
            "id": rid, "event": "push", "conclusion": conclusion, "head_sha": "main_sha", "html_url": "",
            "run_started_at": f"2026-01-01T{hour}:00:00Z",
        }

    for label, runs, expected in (
        ("later failure", [own(802, "failure"), own(801, "success")], None),
        ("later cancellation", [own(803, "cancelled"), own(801, "success")], None),
        ("later success", [own(804, "success"), own(802, "failure")], "804"),
        ("older run repeated later, green", [own(802, "failure"), own(801, "success", 11)], "801"),
        ("older run repeated later, red", [own(802, "success"), own(801, "failure", 11)], None),
        ("own failure, same tree elsewhere", [own(805, "failure")], None),
        ("no run on the commit, same tree elsewhere", [], "101"),
    ):
        m13, _ = find_same_tree_run(
            "o/r", "main_sha",
            required_substrings=reqs, min_jobs=3,
            tree_fetcher=tf,
            exact_runs_fetcher=lambda _r, _w, _s, rs=runs: rs,
            page_fetcher=lambda _r, _w, _p: [
                {"id": 101, "conclusion": "success", "head_sha": "pr_full", "html_url": ""}
            ],
            jobs_fetcher=lambda _r, _id: full_jobs,
        )
        assert (m13 or {}).get("id") == expected, f"{label}: expected {expected}, got {m13}"

    print("FIND_SAME_TREE_CI_RUN_SELF_TEST_OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Find a successful full workflow run matching HEAD's git tree SHA.")
    ap.add_argument("--repo", help="GitHub owner/repo")
    ap.add_argument("--commit", default="HEAD", help="Target git commit SHA (default HEAD)")
    ap.add_argument("--workflow", default="ci.yml", help="Workflow filename")
    ap.add_argument("--current-run-id", default="", help="Exclude this run ID from matching")
    ap.add_argument("--required-job", action="append", default=[], help="Required job name substring (repeatable)")
    ap.add_argument("--min-jobs", type=int, default=1, help="Minimum number of jobs in matched run")
    ap.add_argument("--allow-skipped", action="append", default=[], help="Allowed skipped job name substring")
    ap.add_argument("--github-output", default="", help="Optional path to append key=value outputs")
    ap.add_argument("--self-test", action="store_true", help="Run offline self-tests")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()
    if not args.repo:
        ap.error("--repo is required unless --self-test is passed")

    match, tree_sha = find_same_tree_run(
        args.repo,
        args.commit,
        workflow=args.workflow,
        current_run_id=args.current_run_id,
        required_substrings=tuple(args.required_job),
        min_jobs=args.min_jobs,
        allow_skipped_substrings=tuple(args.allow_skipped),
    )
    if match:
        print(
            f"SAME_TREE_FULL_RUN_ID={match['id']} wf={args.workflow} tree={match['tree_sha']} "
            f"commit={match['head_sha']} jobs={match['job_count']} url={match['html_url']}"
        )
        if args.github_output:
            _write_github_output(
                Path(args.github_output),
                {
                    "found": "true",
                    "run_id": match["id"],
                    "run_url": match["html_url"],
                    "head_sha": match["head_sha"],
                    "tree_sha": match["tree_sha"],
                    "event": match["event"],
                },
            )
    else:
        print(f"SAME_TREE_FULL_RUN_NONE wf={args.workflow} tree={tree_sha}")
        if args.github_output:
            _write_github_output(
                Path(args.github_output),
                {
                    "found": "false",
                    "run_id": "",
                    "run_url": "",
                    "head_sha": "",
                    "tree_sha": tree_sha,
                    "event": "",
                },
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
