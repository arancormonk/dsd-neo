#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the job-lock check and PR cleanup without contacting GitHub."""

import copy
import importlib.util
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / "tools" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


locks = load("check_ci_concurrency")
cleanup = load("ci_cancel_closed_pr")
WORKFLOW = """name: test
on: workflow_dispatch
jobs:
  build:
    runs-on: ubuntu-latest
    steps:
      - run: echo checked
"""
LOCKED = WORKFLOW.replace(
    "    steps:\n",
    "    concurrency:\n"
    "      group: release-publish\n"
    "      cancel-in-progress: false\n"
    "      queue: max\n"
    "    steps:\n",
)
PR = {
    "number": 12,
    "state": "closed",
    "created_at": "2026-10-01T10:00:00Z",
    "closed_at": "2026-10-01T11:00:00Z",
    "base": {"repo": {"id": 1}},
    "head": {"repo": {"id": 2}, "ref": "fix/branch"},
}
RUN = {
    "id": 34,
    "event": "pull_request",
    "status": "in_progress",
    "repository": {"id": 1},
    "head_repository": {"id": 2},
    "head_branch": "fix/branch",
    "created_at": "2026-10-01T10:30:00Z",
    "pull_requests": [],
}


ALL_LOCKS = {lock for held in locks.LOCKS.values() for lock in held.values()}


class JobLockTests(unittest.TestCase):
    def assert_rejected(self, source, *args):
        with self.assertRaises(ValueError):
            locks.check_workflow(source, *args)

    def test_repository(self):
        # The whole tree through the entry point, as workflow_lint.sh runs it.
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools/check_ci_concurrency.py")],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        with_argument = subprocess.run(
            [sys.executable, str(ROOT / "tools/check_ci_concurrency.py"), "x.yml"],
            cwd=ROOT,
            capture_output=True,
            check=False,
        )
        self.assertEqual(with_argument.returncode, 2)

    def test_which_jobs_share_a_lock(self):
        # Stated apart from the table, so that a wrong table fails too: the
        # publishers poll for the release the creator makes, and the two AUR
        # packages have nothing to wait for each other for.
        release = {job for held in locks.LOCKS.values() for job in held}
        release -= {"update-aur-git", "update-aur-release"}
        self.assertEqual(
            release,
            {
                "publish-apk",
                "publish-appimage",
                "publish-native-msvc",
                "publish-portable-dmg",
                "update-nightly-tag",
            },
        )
        for held in locks.LOCKS.values():
            for job in release & set(held):
                self.assertEqual(held[job], "release-publish")
        aur = locks.LOCKS["linux-ci.yaml"]
        self.assertEqual(aur["update-aur-git"], "aur-dsd-neo-git")
        self.assertEqual(aur["update-aur-release"], "aur-dsd-neo")

    def test_the_release_creator_exists_and_takes_no_lock(self):
        name, writers = "release.yml", {"create-release-metadata"}
        self.assertEqual(locks.UNLOCKED_WRITERS, {name: writers})
        source = (ROOT / ".github/workflows" / name).read_text()
        locks.check_workflow(source, None, writers)
        self.assert_rejected(
            source.replace("  create-release-metadata:\n", "  other:\n"), None, writers
        )

    def test_each_lock_stays_on_its_own_job(self):
        for name, held in locks.LOCKS.items():
            source = (ROOT / ".github/workflows" / name).read_text()
            for job, lock in held.items():
                with self.subTest(workflow=name, job=job):
                    for other in ALL_LOCKS - {lock}:
                        self.assert_rejected(source, {**held, job: other})
                    start = source.index(f"\n  {job}:\n")
                    unlocked = source[:start] + source[start:].replace(
                        locks.lock_block(lock) + "\n", "", 1
                    )
                    self.assertNotEqual(unlocked, source)
                    self.assert_rejected(unlocked, held)

    def test_jobs_without_a_lock_are_left_to_github(self):
        locks.check_workflow(WORKFLOW)
        locks.check_workflow(LOCKED, {"build": "release-publish"})
        self.assert_rejected(LOCKED)
        self.assert_rejected(WORKFLOW, {"build": "release-publish"})
        self.assert_rejected(WORKFLOW, {"gone": "release-publish"})
        self.assert_rejected(WORKFLOW.replace("    runs-on: ubuntu-latest\n", ""))
        self.assert_rejected("on: push\njobs:\n  build:\n")

    def test_other_spellings_of_a_group_are_rejected(self):
        for setting in (
            "    concurrency: ci-worker-01\n",
            "    concurrency: {group: ci-worker-01}\n",
            '    "concurrency": ci-worker-01\n',
            "    ? concurrency\n    : ci-worker-01\n",
        ):
            with self.subTest(setting=setting):
                self.assert_rejected(
                    WORKFLOW.replace("    steps:\n", setting + "    steps:\n")
                )
        reindented = "\n".join(
            "  " + line if line.startswith("    ") else line
            for line in LOCKED.splitlines()
        )
        self.assert_rejected(reindented)
        self.assert_rejected(reindented, {"build": "release-publish"})
        self.assert_rejected(
            "on: push\njobs:\n  build:\n    {runs-on: x, concurrency: y}\n"
        )
        self.assert_rejected("on: push\njobs: {build: {concurrency: y}}\n")

    def test_lock_settings_are_exact(self):
        for old, new in (
            ("      queue: max\n", "      queue: single\n"),
            ("      queue: max\n", "      queue: max'\n"),
            ("      queue: max\n", ""),
            ("cancel-in-progress: false", "cancel-in-progress: true"),
            ("group: release-publish", "group: release-publish'"),
            ("group: release-publish", "group: release-publish-${{ github.ref }}"),
        ):
            with self.subTest(new=new):
                self.assert_rejected(
                    LOCKED.replace(old, new), {"build": "release-publish"}
                )

    def test_jobs_that_may_publish_need_the_lock(self):
        def granting(lines, source=WORKFLOW):
            return source.replace("    steps:\n", lines + "    steps:\n")

        write = "    permissions:\n      actions: read\n      contents: write # why\n"
        self.assert_rejected(granting(write))
        locks.check_workflow(granting(write), None, {"build"})
        locks.check_workflow(granting(write, LOCKED), {"build": "release-publish"})
        locks.check_workflow(granting("    permissions: {}\n"))
        locks.check_workflow(
            granting("    permissions:\n      contents: read # no contents: write\n")
        )
        for unreadable in (
            "    permissions: {contents: write}\n",
            "    permissions: write-all\n",
            "    permissions:\n      contents: write\n      contents: read\n",
            "    permissions:\n      contents: 'write'\n",
            "    permissions:\n      contents: # why\n        write\n",
            "    permissions:\n      actions: &level write\n      contents: *level\n",
        ):
            with self.subTest(permissions=unreadable):
                self.assert_rejected(granting(unreadable))
        locks.check_workflow("# permissions are set per job\n" + WORKFLOW)
        self.assert_rejected("\ufeff" + WORKFLOW)
        self.assert_rejected("on: push\njobs:\n  # build:\n")
        for head in (
            "permissions:\n  contents: write\n",
            "permissions: write-all\n",
            '"permissions": {contents: write}\n',
            "? permissions\n: write-all\n",
        ):
            with self.subTest(head=head):
                self.assert_rejected(WORKFLOW.replace("jobs:\n", head + "jobs:\n"))
        self.assert_rejected(
            WORKFLOW.replace("echo checked", "git clone aur@aur.archlinux.org:x.git")
        )
        self.assert_rejected("env:\n  AUR: aur@aur.archlinux.org\n" + WORKFLOW)

    def test_only_the_changes_workflow_is_called(self):
        call = "on: push\njobs:\n  call:\n    uses: {}\n"
        locks.check_workflow(call.format(locks.CHANGES_WORKFLOW + " # reason"))
        self.assert_rejected(call.format("owner/repo/.github/workflows/build.yml@main"))

    def test_matrices_are_literal_unlimited_and_always_expand(self):
        matrix = WORKFLOW.replace(
            "    steps:\n",
            "    needs: changes\n    if: ${{ !cancelled() }}\n"
            "    strategy:\n      fail-fast: false\n      matrix:\n        include:\n"
            "          - arch: x64\n    steps:\n",
        )
        locks.check_workflow(matrix)
        condition = "if: ${{ !cancelled() }}"
        for old, new in (
            ("fail-fast: false", "max-parallel: 1"),
            ("        include:\n", "        arch: [x64, arm64]\n        include:\n"),
            ("        include:\n          - arch: x64\n", "        include: ${{ x }}\n"),
            ("          - arch: x64\n", ""),
            ("          - arch: x64\n", "            arch: x64\n"),
            ("          - arch: x64\n", "          *legs\n"),
            ("          - arch: x64\n", '          "\\x24{{ fromJSON(x) }}"\n'),
            ("arch: x64", "arch: ${{ needs.changes.outputs.native_needed }}"),
            (condition, "if: needs.changes.outputs.native_needed == 'true'"),
            ("needs: changes", "needs: [*classifier]"),
            ("needs: changes", "needs:\n      - changes"),
        ):
            with self.subTest(new=new):
                self.assert_rejected(matrix.replace(old, new))
        self.assert_rejected(
            matrix.replace("needs: changes", "needs: [changes]").replace(
                condition, "if: needs.changes.outputs.native_needed == 'true'"
            )
        )

    def test_aliases_and_duplicates_are_rejected(self):
        for invalid in (
            WORKFLOW.replace("  build:\n", "  build: &build\n"),
            WORKFLOW.replace("    steps:\n", "    steps: &steps\n"),
            WORKFLOW + "  test:\n    runs-on: ubuntu-latest\n    steps: *steps\n",
            WORKFLOW.replace("    steps:\n", "    <<: *hidden\n    steps:\n"),
            WORKFLOW.replace("    steps:\n", "    runs-on: other\n    steps:\n"),
            WORKFLOW + WORKFLOW[WORKFLOW.index("  build:") :],
        ):
            with self.subTest(workflow=invalid):
                self.assert_rejected(invalid)


class ClassifierDependenciesTests(unittest.TestCase):
    def test_dispatch_does_not_cancel_push_validation(self):
        for path in (ROOT / ".github/workflows").glob("*.y*ml"):
            source = path.read_text()
            if "  workflow_dispatch:" not in source or "  push:" not in source:
                continue
            with self.subTest(workflow=path.name):
                concurrency = locks.block(source, "concurrency", 0)
                self.assertIn("${{ github.event_name }}", concurrency)

    @unittest.skipUnless(
        os.name == "posix" and shutil.which("bash"), "requires a POSIX Bash runner"
    )
    def test_aur_release_never_goes_back(self):
        source = (ROOT / ".github/workflows/linux-ci.yaml").read_text()
        job = source[source.index("\n  update-aur-release:\n") :]
        step = job[job.index("        id: check\n") :].split("      - name:", 1)[0]
        script = textwrap.dedent(step.split("        run: |\n", 1)[1])
        for published, released, needed in (
            ("2.9.0", "2.10.0", "true"),
            ("2.10.0", "2.9.0", "false"),
            ("2.10.0", "2.10.0", "true"),  # same version, new checksum
            (None, "2.9.0", "true"),  # a new package
            ("", "2.9.0", None),  # unreadable: stop
        ):
            # Python 3.8, on Ubuntu 20.04, has no parenthesized context managers.
            with self.subTest(
                published=published, released=released
            ), tempfile.TemporaryDirectory() as tmp:
                package = pathlib.Path(tmp, "aur-package")
                package.mkdir()
                # PKGBUILD may compute the version; .SRCINFO has the result.
                (package / "PKGBUILD").write_text(
                    f"pkgver=$_ver\nsha256sums=('{'0' * 64}')\n"
                )
                if published is not None:
                    (package / ".SRCINFO").write_text(
                        f"pkgbase = x\n\tpkgver = {published}\n\tpkgrel = 1\n"
                    )
                output = pathlib.Path(tmp, "output")
                run = script.replace(
                    "${{ steps.release_meta.outputs.pkgver }}", released
                ).replace("${{ steps.release_meta.outputs.sha256 }}", "1" * 64)
                self.assertNotIn("${{", run)
                result = subprocess.run(
                    ["bash", "-euo", "pipefail", "-c", run],
                    cwd=tmp,
                    env={**os.environ, "GITHUB_OUTPUT": str(output)},
                    check=False,
                    capture_output=True,
                )
                self.assertEqual(result.returncode == 0, needed is not None)
                self.assertEqual(
                    output.read_text() if output.exists() else None,
                    None
                    if needed is None
                    else f"current_pkgver={published or 0}\nneeds_update={needed}\n",
                )

    def test_codeql_categories_do_not_follow_the_matrix(self):
        # The default category lists every matrix value, so a change to the
        # matrix would orphan the results already uploaded for main.
        source = (ROOT / ".github/workflows/codeql.yml").read_text()
        for action in ("analyze", "upload-sarif"):
            self.assertRegex(
                source,
                rf"\n        uses: github/codeql-action/{action}@.*\n        with:\n"
                r"          category: /language:\$\{\{ matrix\.language \}\}\n",
            )

    def test_publishing_survives_skipped_classifier_but_requires_successful_builds(self):
        cases = {
            "linux-ci.yaml": {
                "update-nightly-tag": ("build-linux",),
                "update-aur-git": ("build-linux", "validate-release-tag"),
                "update-aur-release": ("build-linux", "validate-release-tag"),
            },
            "android-ci.yaml": {
                "aab-status": ("build-apk",),
                "publish-apk": ("build-apk", "qt-ui-tests"),
            },
        }
        # These predicates need a status function to override GitHub's implicit
        # success() across the skipped PR-only classifier. Removing that alone
        # must fail even when all explicit result comparisons remain present.
        for workflow, jobs in cases.items():
            source = (ROOT / ".github/workflows" / workflow).read_text()
            for name, dependencies in jobs.items():
                job = re.search(rf"(?ms)^  {name}:\n(.*?)(?=^  [\w-]+:|\Z)", source)[1]
                predicate = re.search(r"(?m)^    if: (.*(?:\n {6,}.*)*)", job)[1]
                with self.subTest(workflow=workflow, job=name):
                    self.assertIn("!cancelled()", predicate)
                    self.assertNotIn("always()", predicate)
                    for dependency in dependencies:
                        self.assertIn(f"needs.{dependency}.result == 'success'", predicate)
                    if name == "publish-apk":
                        self.assertIn("needs.build-apk.outputs.signed == 'true'", predicate)
                    if name == "update-aur-release":
                        self.assertIn("startsWith(github.ref, 'refs/tags/v')", predicate)

    @unittest.skipUnless(
        os.name == "posix" and shutil.which("bash"), "requires a POSIX Bash runner"
    )
    def test_runner_without_ripgrep_installs_it_and_install_errors_fail(self):
        workflow = (ROOT / ".github/workflows/ci-changes.yml").read_text()
        setup = re.search(
            r"      - name: Install classifier dependencies\n        run: \|\n"
            r"((?:          .+\n)+)",
            workflow,
        )
        self.assertIsNotNone(setup)
        command = [shutil.which("bash"), "-e", "-c", textwrap.dedent(setup[1])]
        with tempfile.TemporaryDirectory() as tmp:
            directory = pathlib.Path(tmp)
            log = directory / "apt.log"
            # The block runs tools/ci_apt_update.sh from the checkout. That
            # wrapper needs bash and id on PATH; one attempt keeps the failure
            # case free of retry waits.
            os.symlink(shutil.which("bash"), directory / "bash")
            env = {
                **os.environ,
                "PATH": tmp,
                "CI_TEST_BIN": tmp,
                "CI_TEST_APT_LOG": str(log),
                "CI_TEST_CHMOD": shutil.which("chmod"),
                "CI_TEST_APT_FAIL": "0",
                "CI_APT_UPDATE_ATTEMPTS": "1",
            }
            commands = {
                "sudo": '#!/bin/sh\nexec "$@"\n',
                "id": "#!/bin/sh\necho 1000\n",
                "apt-get": """#!/bin/sh
[ "$CI_TEST_APT_FAIL" = 0 ] || exit 42
printf '%s\\n' "$*" >> "$CI_TEST_APT_LOG"
if [ "$1" = install ]; then
  printf '#!/bin/sh\\nexit 0\\n' > "$CI_TEST_BIN/rg"
  "$CI_TEST_CHMOD" +x "$CI_TEST_BIN/rg"
fi
""",
            }
            for name, content in commands.items():
                path = directory / name
                path.write_text(content)
                path.chmod(0o755)
            # PATH contains no rg, matching the hosted image that failed. A
            # second invocation must reuse the tool instead of installing again.
            subprocess.run(command, env=env, cwd=ROOT, check=True, capture_output=True)
            self.assertTrue(os.access(directory / "rg", os.X_OK))
            subprocess.run(command, env=env, cwd=ROOT, check=True, capture_output=True)
            self.assertEqual(
                log.read_text().splitlines(),
                ["update", "install -y --no-install-recommends ripgrep"],
            )
            (directory / "rg").unlink()
            result = subprocess.run(
                command,
                env={**env, "CI_TEST_APT_FAIL": "1"},
                cwd=ROOT,
                capture_output=True,
                check=False,
            )
            self.assertEqual(result.returncode, 42)
            self.assertFalse((directory / "rg").exists())


class FakeAPI:
    def __init__(self):
        self.pr = copy.deepcopy(PR)
        self.open_prs = []
        self.runs = [copy.deepcopy(RUN)]
        self.calls = []
        self.cancel_error = False
        self.completed = False
        self.reopen_after_listing = False
        self.stuck = set()

    def __call__(self, path, *, paginate=False, method="GET"):
        self.calls.append((path, method, paginate))
        if path.endswith("/pulls/12"):
            return copy.deepcopy(self.pr)
        if "/pulls?" in path:
            assert paginate
            return [[], self.open_prs]
        if "/actions/runs?" in path:
            assert paginate
            if self.reopen_after_listing:
                self.pr["state"] = "open"
            return [{"workflow_runs": []}, {"workflow_runs": copy.deepcopy(self.runs)}]
        if path.endswith("/cancel"):
            assert method == "POST"
            run_id = int(path.rsplit("/", 2)[-2])
            if self.cancel_error or run_id in self.stuck:
                raise subprocess.CalledProcessError(1, ["gh", "api"], stderr="HTTP 409")
            return None
        if path.endswith("/actions/runs/34"):
            return {"status": "completed" if self.completed else "in_progress"}
        if path.rsplit("/", 1)[-1].isdigit() and int(path.rsplit("/", 1)[-1]) in self.stuck:
            return {"status": "queued"}
        raise AssertionError(f"Unexpected request {path}")

    def cancellations(self):
        return [path for path, method, _ in self.calls if method == "POST"]


class CleanupTests(unittest.TestCase):
    def test_empty_association_after_merge_and_fork_identity(self):
        self.assertTrue(cleanup.belongs_to_pr(RUN, PR, 1))
        for field, value in (
            ("event", "push"),
            ("status", "completed"),
            ("repository", {"id": 99}),
            ("head_repository", {"id": 99}),
            ("head_repository", None),
            ("head_branch", "another-branch"),
            ("created_at", "2026-10-01T09:00:00Z"),
            ("created_at", "2026-10-01T11:01:00Z"),
            ("pull_requests", [{"number": 13}]),
            ("pull_requests", [{"number": 12}, {"number": 13}]),
        ):
            with self.subTest(field=field, value=value):
                self.assertFalse(cleanup.belongs_to_pr({**RUN, field: value}, PR, 1))

    def test_matching_explicit_association(self):
        self.assertTrue(
            cleanup.belongs_to_pr({**RUN, "pull_requests": [{"number": 12}]}, PR, 1)
        )

    def test_deleted_fork_does_not_match_another_fork(self):
        pr = copy.deepcopy(PR)
        pr["head"]["repo"] = None
        self.assertFalse(cleanup.belongs_to_pr(RUN, pr, 1))

    def test_all_pages_are_snapshotted_and_duplicate_runs_cancel_once(self):
        api = FakeAPI()
        api.runs.append({**RUN, "id": 35, "status": "pending"})
        self.assertEqual(cleanup.cancel_closed_pr("owner/repo", 12, api), [34, 35])
        self.assertEqual(len(api.cancellations()), 2)
        listing = [
            i for i, (path, _, _) in enumerate(api.calls) if "/actions/runs?" in path
        ]
        posting = [i for i, (_, method, _) in enumerate(api.calls) if method == "POST"]
        self.assertLess(max(listing), min(posting))

    def test_open_pr_and_reopened_pr_are_preserved(self):
        for reopen_later in (False, True):
            with self.subTest(reopen_later=reopen_later):
                api = FakeAPI()
                if reopen_later:
                    api.reopen_after_listing = True
                else:
                    api.pr["state"] = "open"
                self.assertEqual(cleanup.cancel_closed_pr("owner/repo", 12, api), [])
                self.assertEqual(api.cancellations(), [])

    def test_other_open_pr_on_same_source_branch_is_preserved(self):
        api = FakeAPI()
        api.open_prs = [{**PR, "number": 13, "state": "open"}]
        self.assertEqual(cleanup.cancel_closed_pr("owner/repo", 12, api), [])
        self.assertEqual(api.cancellations(), [])

    def test_other_fork_with_same_branch_does_not_block_cleanup(self):
        api = FakeAPI()
        other = copy.deepcopy(PR)
        other["head"]["repo"]["id"] = 99
        api.open_prs = [other]
        self.assertEqual(cleanup.cancel_closed_pr("owner/repo", 12, api), [34])

    def test_completion_race_is_harmless_but_api_failure_is_not_hidden(self):
        api = FakeAPI()
        api.cancel_error = True
        api.completed = True
        self.assertEqual(cleanup.cancel_closed_pr("owner/repo", 12, api), [])
        api.completed = False
        with self.assertRaises(cleanup.CancelFailed) as raised:
            cleanup.cancel_closed_pr("owner/repo", 12, api)
        self.assertEqual(raised.exception.run_ids, [34])

    def test_stuck_run_does_not_stop_the_other_cancellations(self):
        # A run GitHub keeps "queued" but will not cancel, listed first, must not
        # leave the PR's later runs going; the job still fails, naming it.
        api = FakeAPI()
        api.runs = [{**RUN, "id": 33, "status": "queued"}, *api.runs]
        api.runs.append({**RUN, "id": 35, "status": "pending"})
        api.stuck = {33}
        with self.assertRaises(cleanup.CancelFailed) as raised:
            cleanup.cancel_closed_pr("owner/repo", 12, api)
        self.assertEqual(raised.exception.run_ids, [33])
        self.assertEqual(
            api.cancellations(),
            [
                "repos/owner/repo/actions/runs/33/cancel",
                "repos/owner/repo/actions/runs/34/cancel",
                "repos/owner/repo/actions/runs/35/cancel",
            ],
        )


if __name__ == "__main__":
    unittest.main()
