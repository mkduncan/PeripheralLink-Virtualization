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
import subprocess
import sys
from pathlib import Path
from typing import Callable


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
        data = _gh_api_json(f"repos/{repo}/git/commits/{commit_sha}")
        return str((data.get("tree") or {}).get("sha") or "")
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
                f"repos/{r}/actions/workflows/{wf}/runs?head_sha={sha}&status=success&per_page=30"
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
            _gh_api_json(f"repos/{r}/actions/runs/{rid}/jobs?per_page=50").get("jobs", [])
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
            if head_sha not in tree_cache:
                tree_cache[head_sha] = tree_fetcher(repo, head_sha)
            if tree_cache[head_sha] != target_tree:
                continue
            jobs = jobs_fetcher(repo, int(rid))
            if not _jobs_satisfy_full_suite(jobs, required_substrings, min_jobs, allow_skipped_substrings):
                continue
            return {
                "id": rid,
                "head_sha": head_sha,
                "html_url": str(run.get("html_url") or ""),
                "tree_sha": target_tree,
                "job_count": len(jobs),
            }
        return None

    if exact_runs_fetcher is not None:
        found = _check_runs(exact_runs_fetcher(repo, workflow, target_commit))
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
                },
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
