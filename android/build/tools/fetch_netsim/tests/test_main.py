# Copyright 2026 - The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Hermetic unit tests for fetch_netsim main module."""

import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

# find_spec("pkg.sub") imports "pkg" and raises ModuleNotFoundError if absent.
if importlib.util.find_spec("oauth2client") is None:
    oauth2client_mod = types.ModuleType("oauth2client")
    oauth2client_mod.__path__ = []
    client_mod = types.ModuleType("oauth2client.client")
    client_mod.AccessTokenCredentials = mock.MagicMock
    client_mod.AccessTokenCredentialsError = type(
        "AccessTokenCredentialsError", (Exception,), {}
    )
    setattr(oauth2client_mod, "client", client_mod)
    sys.modules.setdefault("oauth2client", oauth2client_mod)
    sys.modules.setdefault("oauth2client.client", client_mod)

if importlib.util.find_spec("googleapiclient") is None:
    gapiclient_mod = types.ModuleType("googleapiclient")
    gapiclient_mod.__path__ = []
    errors_mod = types.ModuleType("googleapiclient.errors")
    errors_mod.HttpError = type("HttpError", (Exception,), {})
    discovery_mod = types.ModuleType("googleapiclient.discovery")
    http_mod = types.ModuleType("googleapiclient.http")
    setattr(gapiclient_mod, "errors", errors_mod)
    setattr(gapiclient_mod, "discovery", discovery_mod)
    setattr(gapiclient_mod, "http", http_mod)
    sys.modules.setdefault("googleapiclient", gapiclient_mod)
    sys.modules.setdefault("googleapiclient.errors", errors_mod)
    sys.modules.setdefault("googleapiclient.discovery", discovery_mod)
    sys.modules.setdefault("googleapiclient.http", http_mod)

if importlib.util.find_spec("tqdm") is None:
    tqdm_mod = types.ModuleType("tqdm")
    tqdm_mod.tqdm = mock.MagicMock
    sys.modules.setdefault("tqdm", tqdm_mod)

from aemu import main


def make_fake_unzip(
    include_proto: bool = True, proto_files: dict[str, str] | None = None
):
    """Creates a fake unzip_artifact side_effect."""

    def _unzip(ab_client, dest, name, artifact, bid):
        dest_path = Path(dest)
        dest_path.mkdir(parents=True, exist_ok=True)
        (dest_path / "netsim").write_text("netsim binary")
        (dest_path / "netsimd").write_text("netsimd binary")
        if include_proto:
            files = (
                proto_files
                if proto_files is not None
                else {
                    "netsim/common.proto": (
                        f'syntax = "proto3";\npackage netsim;\n// {name}\n'
                    ),
                    "rootcanal/configuration.proto": (
                        f'syntax = "proto3";\npackage rootcanal;\n// {name}\n'
                    ),
                }
            )
            for rel_path, content in files.items():
                p = dest_path / "proto" / rel_path
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(content)

    return _unzip


class FetchNetsimMainTest(unittest.TestCase):
    """Hermetic unit tests for obtain() and fetch_and_commit()."""

    def setUp(self):
        super().setUp()
        self.temp_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp_dir.cleanup)
        self.base_dir = Path(self.temp_dir.name)

        subprocess.run(
            ["git", "init", str(self.base_dir)],
            check=True,
            capture_output=True,
        )
        subprocess.run(
            [
                "git",
                "-C",
                str(self.base_dir),
                "config",
                "user.name",
                "Test User",
            ],
            check=True,
            capture_output=True,
        )
        subprocess.run(
            [
                "git",
                "-C",
                str(self.base_dir),
                "config",
                "user.email",
                "test@google.com",
            ],
            check=True,
            capture_output=True,
        )

        self.repo_commands = []
        real_subprocess_run = subprocess.run

        def fake_subprocess_run(cmd, *popenargs, **kwargs):
            cmd_list = [str(c) for c in cmd]
            if cmd_list and cmd_list[0] == "git":
                kwargs["check"] = True
                return real_subprocess_run(cmd_list, *popenargs, **kwargs)
            if cmd_list and cmd_list[0] == "repo":
                self.repo_commands.append(cmd_list)
                return subprocess.CompletedProcess(
                    args=cmd_list, returncode=0
                )
            return real_subprocess_run(cmd, *popenargs, **kwargs)

        self.run_patcher = mock.patch(
            "aemu.main.subprocess.run", side_effect=fake_subprocess_run
        )
        self.mock_run = self.run_patcher.start()
        self.addCleanup(self.run_patcher.stop)

        self.build_client_patcher = mock.patch("aemu.main.AndroidBuildClient")
        self.mock_build_client = self.build_client_patcher.start()
        self.addCleanup(self.build_client_patcher.stop)

        self.find_repo_root_patcher = mock.patch(
            "aemu.main.find_repo_root", return_value=self.base_dir
        )
        self.mock_find_repo_root = self.find_repo_root_patcher.start()
        self.addCleanup(self.find_repo_root_patcher.stop)

        self.configure_logging_patcher = mock.patch(
            "aemu.main.configure_logging"
        )
        self.mock_configure_logging = self.configure_logging_patcher.start()
        self.addCleanup(self.configure_logging_patcher.stop)

        self.args = argparse.Namespace(
            token="fake-token",
            artifact="netsim-{target}-{bid}.zip",
            prefix="netsim",
            dry_run=False,
            dest=str(self.base_dir),
            dest_branch="studio-main",
            branch="git_main-netsim-dev",
            targets="linux_x64,mac_x64,mac_aarch64,windows_x64",
            reviewers="rev@google.com",
            cc="cc@google.com",
            netsim_version=None,
            canary_version=None,
            buganizer_id=None,
        )

    def get_git_files(self) -> set[str]:
        """Returns the set of files tracked or staged in git index."""
        res = subprocess.run(
            ["git", "-C", str(self.base_dir), "ls-files"],
            capture_output=True,
            text=True,
            check=True,
        )
        return set(res.stdout.splitlines())

    def get_head_files(self) -> set[str]:
        """Returns the set of files committed in HEAD."""
        res = subprocess.run(
            [
                "git",
                "-C",
                str(self.base_dir),
                "ls-tree",
                "-r",
                "--name-only",
                "HEAD",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        return set(res.stdout.splitlines())

    @mock.patch("aemu.main.unzip_artifact")
    def test_obtain_moves_proto_to_base_dir_and_strips_from_target_dir(
        self, mock_unzip
    ):
        """obtain() with default update_proto=True stages proto at base_dir/proto."""
        mock_unzip.side_effect = make_fake_unzip(include_proto=True)
        main.obtain(
            self.args,
            "16756866",
            "linux_x64",
            self.base_dir,
            "submitted",
        )

        proto_common = self.base_dir / "proto" / "netsim" / "common.proto"
        proto_config = (
            self.base_dir / "proto" / "rootcanal" / "configuration.proto"
        )
        self.assertTrue(proto_common.exists())
        self.assertTrue(proto_config.exists())
        self.assertFalse((self.base_dir / "linux-x86_64" / "proto").exists())

        common_text = proto_common.read_text(encoding="utf-8")
        self.assertIn("netsim_linux_x64", common_text)

        staged_files = self.get_git_files()
        self.assertIn("proto/netsim/common.proto", staged_files)
        self.assertIn("proto/rootcanal/configuration.proto", staged_files)
        self.assertIn("linux-x86_64/netsimd", staged_files)
        self.assertIn("linux-x86_64/netsim", staged_files)

    @mock.patch("aemu.main.unzip_artifact")
    def test_obtain_replaces_existing_base_dir_proto(self, mock_unzip):
        """obtain() replaces existing tracked proto and cleans up obsolete."""
        obsolete_file = self.base_dir / "proto" / "netsim" / "obsolete.proto"
        obsolete_file.parent.mkdir(parents=True, exist_ok=True)
        obsolete_file.write_text("syntax = \"proto3\"; // obsolete")
        subprocess.run(
            ["git", "-C", str(self.base_dir), "add", "proto"], check=True
        )
        subprocess.run(
            [
                "git",
                "-C",
                str(self.base_dir),
                "commit",
                "-m",
                "add obsolete proto",
            ],
            check=True,
        )

        mock_unzip.side_effect = make_fake_unzip(include_proto=True)
        main.obtain(
            self.args,
            bid="12345",
            target="linux_x64",
            base_dir=self.base_dir,
            build_type="submitted",
            update_proto=True,
        )

        self.assertFalse(obsolete_file.exists())
        staged_files = self.get_git_files()
        self.assertNotIn("proto/netsim/obsolete.proto", staged_files)
        self.assertIn("proto/netsim/common.proto", staged_files)

    @mock.patch("aemu.main.unzip_artifact")
    def test_obtain_replaces_untracked_existing_base_dir_proto(
        self, mock_unzip
    ):
        """obtain() replaces untracked proto dir without git rm exit 128."""
        untracked_file = self.base_dir / "proto" / "netsim" / "untracked.proto"
        untracked_file.parent.mkdir(parents=True, exist_ok=True)
        untracked_file.write_text("syntax = \"proto3\"; // untracked")

        mock_unzip.side_effect = make_fake_unzip(include_proto=True)
        main.obtain(
            self.args,
            bid="12345",
            target="linux_x64",
            base_dir=self.base_dir,
            build_type="submitted",
            update_proto=True,
        )

        self.assertFalse(untracked_file.exists())
        staged_files = self.get_git_files()
        self.assertIn("proto/netsim/common.proto", staged_files)
        self.assertNotIn("proto/netsim/untracked.proto", staged_files)

    @mock.patch("aemu.main.unzip_artifact")
    def test_obtain_strips_target_proto_preserving_base_when_update_proto_false(
        self, mock_unzip
    ):
        """obtain() with update_proto=False strips dest/proto preserving base."""
        base_proto = self.base_dir / "proto" / "netsim" / "common.proto"
        base_proto.parent.mkdir(parents=True, exist_ok=True)
        sentinel_content = "syntax = \"proto3\"; // SENTINEL CONTENT"
        base_proto.write_text(sentinel_content)
        subprocess.run(
            ["git", "-C", str(self.base_dir), "add", "proto"], check=True
        )

        mock_unzip.side_effect = make_fake_unzip(
            include_proto=True,
            proto_files={
                "netsim/common.proto": (
                    "syntax = \"proto3\"; // ARCHIVE OVERRIDE"
                )
            },
        )

        main.obtain(
            self.args,
            bid="12345",
            target="mac_x64",
            base_dir=self.base_dir,
            build_type="submitted",
            update_proto=False,
        )

        dest = self.base_dir / "darwin-x86_64"
        self.assertFalse((dest / "proto").exists())
        self.assertEqual(base_proto.read_text(), sentinel_content)
        staged_files = self.get_git_files()
        self.assertIn("darwin-x86_64/netsimd", staged_files)

    @mock.patch("aemu.main.unzip_artifact")
    def test_obtain_without_proto_in_archive_preserves_legacy_behavior(
        self, mock_unzip
    ):
        """obtain() handles archives lacking proto without creating base proto."""
        mock_unzip.side_effect = make_fake_unzip(include_proto=False)
        main.obtain(
            self.args,
            bid="12345",
            target="linux_x64",
            base_dir=self.base_dir,
            build_type="submitted",
            update_proto=True,
        )

        self.assertFalse((self.base_dir / "proto").exists())
        staged_files = self.get_git_files()
        self.assertIn("linux-x86_64/netsimd", staged_files)
        self.assertIn("linux-x86_64/netsim", staged_files)

    @mock.patch("aemu.main.unzip_artifact")
    def test_fetch_and_commit_updates_proto_once_and_strips_all_target_subdirs(
        self, mock_unzip
    ):
        """fetch_and_commit() updates proto once and commits across targets."""
        mock_unzip.side_effect = make_fake_unzip(include_proto=True)
        main.fetch_and_commit(
            self.args,
            bid="12345",
            build_type="submitted",
            destination_dir=self.base_dir,
        )

        head_files = self.get_head_files()
        self.assertIn("proto/netsim/common.proto", head_files)
        self.assertIn("proto/rootcanal/configuration.proto", head_files)

        common_proto = (
            self.base_dir / "proto" / "netsim" / "common.proto"
        ).read_text(encoding="utf-8")
        self.assertIn("netsim_linux_x64", common_proto)
        self.assertNotIn("netsim_mac_x64", common_proto)

        expected_targets = [
            "linux-x86_64",
            "darwin-x86_64",
            "darwin-aarch64",
            "windows_msvc-x86_64",
        ]
        for t in expected_targets:
            self.assertIn(f"{t}/netsimd", head_files)
            self.assertIn(f"{t}/netsim", head_files)
            self.assertFalse((self.base_dir / t / "proto").exists())
            for hf in head_files:
                self.assertFalse(hf.startswith(f"{t}/proto/"))

        self.assertEqual(len(self.repo_commands), 1)
        self.assertEqual(self.repo_commands[0][0], "repo")
        self.assertEqual(self.repo_commands[0][1], "upload")
        self.assertIn("--destination=studio-main", self.repo_commands[0])

    @mock.patch("aemu.main.unzip_artifact")
    def test_fetch_and_commit_pending_build_updates_proto_on_first_successful_target(
        self, mock_unzip
    ):
        """Pending build updates proto on first successful target if earlier fail."""
        def _unzip_with_failure(ab_client, dest, name, artifact, bid):
            if "linux_x64" in name:
                raise RuntimeError("Simulated failure for linux_x64")
            make_fake_unzip(include_proto=True)(
                ab_client, dest, name, artifact, bid
            )

        mock_unzip.side_effect = _unzip_with_failure
        self.args.targets = "linux_x64, mac_x64,"

        main.fetch_and_commit(
            self.args,
            bid="P12345",
            build_type="pending",
            destination_dir=self.base_dir,
        )

        head_files = self.get_head_files()
        self.assertIn("proto/netsim/common.proto", head_files)
        self.assertIn("proto/rootcanal/configuration.proto", head_files)
        self.assertIn("darwin-x86_64/netsimd", head_files)
        self.assertNotIn("linux-x86_64/netsimd", head_files)
        self.assertFalse((self.base_dir / "darwin-x86_64" / "proto").exists())

        common_proto = (
            self.base_dir / "proto" / "netsim" / "common.proto"
        ).read_text(encoding="utf-8")
        self.assertIn("netsim_mac_x64", common_proto)
        self.assertNotIn("netsim_linux_x64", common_proto)

        self.assertEqual(len(self.repo_commands), 1)
        self.assertIn("--destination=studio-main", self.repo_commands[0])

    @mock.patch("aemu.main.unzip_artifact")
    def test_fetch_and_commit_uses_custom_dest_branch(self, mock_unzip):
        """fetch_and_commit() uploads to custom dest_branch when specified."""
        mock_unzip.side_effect = make_fake_unzip(include_proto=True)
        self.args.dest_branch = "emu-next-canary-release"

        main.fetch_and_commit(
            self.args,
            bid="12345",
            build_type="submitted",
            destination_dir=self.base_dir,
        )

        self.assertEqual(len(self.repo_commands), 1)
        self.assertIn(
            "--destination=emu-next-canary-release", self.repo_commands[0]
        )
        msg = subprocess.run(
            ["git", "-C", str(self.base_dir), "log", "-1", "--pretty=%B"],
            capture_output=True,
            text=True,
            check=True,
        ).stdout
        self.assertIn("--dest-branch emu-next-canary-release", msg)

    def test_prepare_dest_branch_fetches_and_tracks_dest_branch(self):
        """prepare_dest_branch() fetches studio-main and overrides tracking."""
        with tempfile.TemporaryDirectory() as remote_dir:
            subprocess.run(
                ["git", "init", "--bare", remote_dir],
                check=True,
                capture_output=True,
            )
            seed_dir = Path(self.temp_dir.name) / "seed"
            subprocess.run(
                ["git", "clone", remote_dir, str(seed_dir)],
                check=True,
                capture_output=True,
            )
            for key, val in [
                ("user.name", "Test User"),
                ("user.email", "test@google.com"),
            ]:
                subprocess.run(
                    ["git", "-C", str(seed_dir), "config", key, val],
                    check=True,
                    capture_output=True,
                )

            (seed_dir / "state.txt").write_text("emu\n")
            subprocess.run(
                ["git", "-C", str(seed_dir), "add", "state.txt"],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                ["git", "-C", str(seed_dir), "commit", "-m", "emu commit"],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    "git",
                    "-C",
                    str(seed_dir),
                    "push",
                    "origin",
                    "HEAD:refs/heads/emu-main-dev",
                ],
                check=True,
                capture_output=True,
            )

            (seed_dir / "state.txt").write_text("studio\n")
            subprocess.run(
                ["git", "-C", str(seed_dir), "add", "state.txt"],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                ["git", "-C", str(seed_dir), "commit", "-m", "studio commit"],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    "git",
                    "-C",
                    str(seed_dir),
                    "push",
                    "origin",
                    "HEAD:refs/heads/studio-main",
                ],
                check=True,
                capture_output=True,
            )
            studio_sha = subprocess.run(
                ["git", "-C", str(seed_dir), "rev-parse", "HEAD"],
                capture_output=True,
                text=True,
                check=True,
            ).stdout.strip()

            # Simulate a shallow checkout currently pinned to emu-main-dev.
            work_dir = Path(self.temp_dir.name) / "work"
            subprocess.run(
                [
                    "git",
                    "clone",
                    "--depth=1",
                    "--branch",
                    "emu-main-dev",
                    "--origin",
                    "goog",
                    f"file://{remote_dir}",
                    str(work_dir),
                ],
                check=True,
                capture_output=True,
            )

            main.prepare_dest_branch(
                work_dir,
                "netsim-17018400",
                "studio-main",
                dry_run=False,
            )

            self.assertEqual(
                self.repo_commands,
                [
                    [
                        "repo",
                        "start",
                        "netsim-17018400",
                        "--rev",
                        "refs/remotes/goog/studio-main",
                    ]
                ],
            )
            fetched_sha = subprocess.run(
                [
                    "git",
                    "-C",
                    str(work_dir),
                    "rev-parse",
                    "refs/remotes/goog/studio-main",
                ],
                capture_output=True,
                text=True,
                check=True,
            ).stdout.strip()
            self.assertEqual(fetched_sha, studio_sha)
            merge_ref = subprocess.run(
                [
                    "git",
                    "-C",
                    str(work_dir),
                    "config",
                    "--get",
                    "branch.netsim-17018400.merge",
                ],
                capture_output=True,
                text=True,
                check=True,
            ).stdout.strip()
            self.assertEqual(merge_ref, "refs/heads/studio-main")
            remote_cfg = subprocess.run(
                [
                    "git",
                    "-C",
                    str(work_dir),
                    "config",
                    "--get",
                    "branch.netsim-17018400.remote",
                ],
                capture_output=True,
                text=True,
                check=True,
            ).stdout.strip()
            self.assertEqual(remote_cfg, "goog")

    def test_prepare_dest_branch_abandons_existing_branch(self):
        """prepare_dest_branch() drops any stale branch with the same name."""
        with tempfile.TemporaryDirectory() as remote_dir:
            subprocess.run(
                ["git", "init", "--bare", remote_dir],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    "git",
                    "-C",
                    str(self.base_dir),
                    "commit",
                    "--allow-empty",
                    "-m",
                    "init",
                ],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    "git",
                    "-C",
                    str(self.base_dir),
                    "remote",
                    "add",
                    "goog",
                    remote_dir,
                ],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    "git",
                    "-C",
                    str(self.base_dir),
                    "push",
                    "goog",
                    "HEAD:refs/heads/studio-main",
                ],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                ["git", "-C", str(self.base_dir), "branch", "netsim-17018400"],
                check=True,
                capture_output=True,
            )

            main.prepare_dest_branch(
                self.base_dir,
                "netsim-17018400",
                "studio-main",
                dry_run=False,
            )

            self.assertEqual(
                self.repo_commands,
                [
                    ["repo", "abandon", "netsim-17018400", "."],
                    [
                        "repo",
                        "start",
                        "netsim-17018400",
                        "--rev",
                        "refs/remotes/goog/studio-main",
                    ],
                ],
            )

    def test_prepare_dest_branch_dry_run_skips_git_and_repo(self):
        """prepare_dest_branch() is a no-op for non-git dirs when dry_run=True."""
        non_git_dir = Path(self.temp_dir.name) / "plain_dir"
        non_git_dir.mkdir()
        main.prepare_dest_branch(
            non_git_dir,
            "netsim-17018400",
            "studio-main",
            dry_run=True,
        )
        self.assertEqual(self.repo_commands, [])

    def test_find_repo_root_returns_path_without_repo_dir(self):
        """find_repo_root() returns a Path object even when .repo is absent."""
        self.find_repo_root_patcher.stop()
        try:
            with mock.patch.object(Path, "is_dir", return_value=False):
                root = main.find_repo_root(start_directory=self.base_dir)
            self.assertIsInstance(root, Path)
        finally:
            self.find_repo_root_patcher.start()

    def test_get_git_remote_raises_when_empty(self):
        """get_git_remote() raises ValueError when no remotes are configured."""
        with self.assertRaises(ValueError):
            main.get_git_remote(self.base_dir)

    def test_get_git_remote_falls_back_to_first_remote(self):
        """get_git_remote() falls back to the first remote when goog is absent."""
        subprocess.run(
            ["git", "-C", str(self.base_dir), "remote", "add", "aosp", "url1"],
            check=True,
            capture_output=True,
        )
        subprocess.run(
            [
                "git",
                "-C",
                str(self.base_dir),
                "remote",
                "add",
                "origin",
                "url2",
            ],
            check=True,
            capture_output=True,
        )
        self.assertEqual(main.get_git_remote(self.base_dir), "aosp")

    def test_get_git_remote_prefers_goog(self):
        """get_git_remote() prefers goog over other configured remotes."""
        subprocess.run(
            ["git", "-C", str(self.base_dir), "remote", "add", "aosp", "url1"],
            check=True,
            capture_output=True,
        )
        subprocess.run(
            ["git", "-C", str(self.base_dir), "remote", "add", "goog", "url2"],
            check=True,
            capture_output=True,
        )
        self.assertEqual(main.get_git_remote(self.base_dir), "goog")

    @mock.patch("aemu.main.fetch_and_commit")
    @mock.patch("aemu.main.prepare_dest_branch")
    @mock.patch("aemu.main.get_bid", return_value=("17018400", "submitted"))
    def test_main_cli_defaults_dest_branch_to_studio_main(
        self, mock_get_bid, mock_prepare, mock_fetch_and_commit
    ):
        """main() defaults --dest-branch to studio-main."""
        with mock.patch.object(
            sys,
            "argv",
            ["fetch-netsim", "--dest", str(self.base_dir), "--bid", "17018400"],
        ):
            main.main()

        mock_get_bid.assert_called_once()
        mock_prepare.assert_called_once_with(
            self.base_dir.resolve(), "netsim-17018400", "studio-main", False
        )
        passed_args = mock_fetch_and_commit.call_args.args[0]
        self.assertEqual(passed_args.dest_branch, "studio-main")
        self.assertEqual(
            self.repo_commands, [["repo", "abandon", "netsim-17018400", "."]]
        )

    @mock.patch("aemu.main.fetch_and_commit")
    @mock.patch("aemu.main.prepare_dest_branch")
    @mock.patch("aemu.main.get_bid", return_value=("17018400", "submitted"))
    def test_main_cli_overrides_dest_branch(
        self, _mock_get_bid, mock_prepare, mock_fetch_and_commit
    ):
        """main() forwards an explicit --dest-branch override."""
        with mock.patch.object(
            sys,
            "argv",
            [
                "fetch-netsim",
                "--dest",
                str(self.base_dir),
                "--bid",
                "17018400",
                "--dest-branch",
                "emu-next-canary-release",
            ],
        ):
            main.main()

        mock_prepare.assert_called_once_with(
            self.base_dir.resolve(),
            "netsim-17018400",
            "emu-next-canary-release",
            False,
        )
        passed_args = mock_fetch_and_commit.call_args.args[0]
        self.assertEqual(passed_args.dest_branch, "emu-next-canary-release")

    @mock.patch("aemu.main.fetch_and_commit")
    @mock.patch("aemu.main.prepare_dest_branch")
    @mock.patch("aemu.main.get_bid", return_value=("17018400", "submitted"))
    def test_main_resets_only_dest_dir_on_mid_run_failure(
        self, _mock_get_bid, _mock_prepare, mock_fetch_and_commit
    ):
        """main() resets destination_dir without wiping sibling repo edits."""
        dest_dir = self.base_dir / "netsim"
        tracked = dest_dir / "linux-x86_64" / "netsimd"
        tracked.parent.mkdir(parents=True, exist_ok=True)
        tracked.write_text("original")
        sibling = self.base_dir / "vulkan" / "icd.json"
        sibling.parent.mkdir(parents=True, exist_ok=True)
        sibling.write_text("base")
        subprocess.run(
            ["git", "-C", str(self.base_dir), "add", "."],
            check=True,
            capture_output=True,
        )
        subprocess.run(
            ["git", "-C", str(self.base_dir), "commit", "-m", "initial"],
            check=True,
            capture_output=True,
        )
        sibling.write_text("uncommitted sibling edit")

        untracked = dest_dir / "proto" / "netsim" / "new.proto"

        def _fail_mid_run(_args, _bid, _build_type, target_dir):
            tracked.write_text("modified")
            subprocess.run(
                ["git", "-C", str(target_dir), "add", "."],
                check=True,
                capture_output=True,
            )
            untracked.parent.mkdir(parents=True, exist_ok=True)
            untracked.write_text("untracked")
            raise subprocess.CalledProcessError(1, "repo upload")

        mock_fetch_and_commit.side_effect = _fail_mid_run

        with mock.patch.object(
            sys,
            "argv",
            ["fetch-netsim", "--dest", str(dest_dir), "--bid", "17018400"],
        ):
            with self.assertRaises(SystemExit) as ctx:
                main.main()

        self.assertEqual(ctx.exception.code, 1)
        self.assertEqual(tracked.read_text(), "original")
        self.assertFalse(untracked.exists())
        self.assertEqual(sibling.read_text(), "uncommitted sibling edit")
        dest_status = subprocess.run(
            ["git", "-C", str(dest_dir), "status", "--porcelain", "--", "."],
            capture_output=True,
            text=True,
            check=True,
        ).stdout.strip()
        self.assertEqual(dest_status, "")
        self.assertEqual(
            self.repo_commands, [["repo", "abandon", "netsim-17018400", "."]]
        )

    @mock.patch("aemu.main.fetch_and_commit")
    @mock.patch("aemu.main.prepare_dest_branch")
    @mock.patch("aemu.main.get_bid", return_value=("17018400", "submitted"))
    def test_main_cleans_untracked_files_with_relative_dest(
        self, _mock_get_bid, _mock_prepare, mock_fetch_and_commit
    ):
        """main() cleans untracked files on failure even when --dest is relative."""
        dest_dir = self.base_dir / "netsim"
        dest_dir.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            ["git", "-C", str(self.base_dir), "commit", "--allow-empty", "-m", "init"],
            check=True,
            capture_output=True,
        )
        untracked = dest_dir / "linux-x86_64" / "netsimd"

        def _create_untracked_and_fail(_args, _bid, _build_type, target_dir):
            untracked_file = target_dir / "linux-x86_64" / "netsimd"
            untracked_file.parent.mkdir(parents=True, exist_ok=True)
            untracked_file.write_text("partial")
            raise RuntimeError("boom")

        mock_fetch_and_commit.side_effect = _create_untracked_and_fail
        prev_cwd = os.getcwd()
        os.chdir(self.base_dir)
        self.addCleanup(os.chdir, prev_cwd)

        with mock.patch.object(
            sys,
            "argv",
            ["fetch-netsim", "--dest", "./netsim", "--bid", "17018400"],
        ):
            with self.assertRaises(RuntimeError):
                main.main()

        self.assertFalse(untracked.exists())
        self.assertEqual(
            self.repo_commands, [["repo", "abandon", "netsim-17018400", "."]]
        )

    @mock.patch(
        "aemu.main.prepare_dest_branch", side_effect=ValueError("dirty tree")
    )
    @mock.patch("aemu.main.get_bid", return_value=("17018400", "submitted"))
    def test_main_preserves_workspace_when_prepare_dest_branch_fails(
        self, _mock_get_bid, _mock_prepare
    ):
        """main() does not reset pre-existing changes if branch setup fails."""
        tracked = self.base_dir / "tracked.txt"
        tracked.write_text("before")
        subprocess.run(
            ["git", "-C", str(self.base_dir), "add", "tracked.txt"],
            check=True,
            capture_output=True,
        )
        subprocess.run(
            ["git", "-C", str(self.base_dir), "commit", "-m", "initial"],
            check=True,
            capture_output=True,
        )
        tracked.write_text("user edit")

        with mock.patch.object(
            sys,
            "argv",
            ["fetch-netsim", "--dest", str(self.base_dir), "--bid", "17018400"],
        ):
            with self.assertRaises(SystemExit) as ctx:
                main.main()

        self.assertEqual(ctx.exception.code, 1)
        self.assertEqual(tracked.read_text(), "user edit")


if __name__ == "__main__":
    unittest.main()
