#!/usr/bin/env python3
#
# Copyright 2024 - The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the',  help='License');
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an',  help='AS IS' BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
import argparse
import logging
import shutil
import subprocess
import sys
from pathlib import Path

import oauth2client.client
import googleapiclient.errors
from aemu.android_build_client import AndroidBuildClient
from aemu.fetch_artifact import unzip_artifact
from aemu.log import configure_logging


class CustomFormatter(
    argparse.RawTextHelpFormatter, argparse.ArgumentDefaultsHelpFormatter
):
    pass


TARGET_MAP = {
    "windows_x64": "windows_msvc-x86_64",
    "linux_x64": "linux-x86_64",
    "mac_x64": "darwin-x86_64",
    "mac_aarch64": "darwin-aarch64",
}


def run(cmd, dry_run: bool, cwd: Path = None, check: bool = False):
    """Executes a command in a specified working directory.

    Args:
        cmd: A list of strings representing the command to execute.
        dry_run: Whether to skip execution and only log the command.
        cwd: An optional Path object representing the working directory. If
            None, the current working directory is used.
        check: Whether to raise CalledProcessError on non-zero exit code.

    Raises:
        subprocess.CalledProcessError: If check is True and the command exits
            with a non-zero return code.
    """
    if cwd:
        cwd = Path(cwd).absolute()

    cmd = [str(c) for c in cmd]
    if dry_run:
        logging.warning("Dry run! Skipping: %s", " ".join(cmd))
        return None

    logging.warning("Running: %s in %s", " ".join(cmd), cwd)
    return subprocess.run(
        cmd,
        cwd=cwd,
        check=check,
    )


def get_git_remote(destination_dir: Path) -> str:
    """Returns the preferred git remote name configured in destination_dir."""
    result = subprocess.run(
        ["git", "-C", str(destination_dir), "remote"],
        capture_output=True,
        text=True,
        check=True,
    )
    remotes = [line.strip() for line in result.stdout.splitlines() if line.strip()]
    if not remotes:
        raise ValueError(f"No git remote configured in {destination_dir}")
    return "goog" if "goog" in remotes else remotes[0]


def is_shallow_repo(destination_dir: Path) -> bool:
    """Returns True when destination_dir is inside a shallow git repository."""
    result = subprocess.run(
        [
            "git",
            "-C",
            str(destination_dir),
            "rev-parse",
            "--is-shallow-repository",
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    return result.stdout.strip() == "true"


def prepare_dest_branch(
    destination_dir: Path,
    branch_name: str,
    dest_branch: str,
    dry_run: bool,
) -> None:
    """Fetches dest_branch and creates a local repo branch tracking it."""
    if dry_run:
        run(
            ["repo", "start", branch_name],
            dry_run=dry_run,
            cwd=destination_dir,
        )
        return

    remote = get_git_remote(destination_dir)
    remote_ref = f"refs/remotes/{remote}/{dest_branch}"
    fetch_cmd = ["git", "-C", str(destination_dir), "fetch"]
    if is_shallow_repo(destination_dir):
        fetch_cmd.append("--depth=1")
    fetch_cmd.extend([remote, f"+refs/heads/{dest_branch}:{remote_ref}"])
    run(fetch_cmd, dry_run=dry_run, check=True)

    # Clear any leftover local branch with the same name so repo start --rev
    # does not silently check out a stale base from an earlier run.
    existing = subprocess.run(
        ["git", "-C", str(destination_dir), "branch", "--list", branch_name],
        capture_output=True,
        text=True,
        check=True,
    )
    if existing.stdout.strip():
        run(
            ["repo", "abandon", branch_name, "."],
            dry_run=dry_run,
            cwd=destination_dir,
            check=True,
        )

    run(
        ["repo", "start", branch_name, "--rev", remote_ref],
        dry_run=dry_run,
        cwd=destination_dir,
        check=True,
    )
    # Override manifest tracking so repo upload diffs against dest_branch even
    # when the enclosing repo manifest pins common to another branch or remote.
    for key, value in [
        (f"branch.{branch_name}.remote", remote),
        (f"branch.{branch_name}.merge", f"refs/heads/{dest_branch}"),
    ]:
        run(
            ["git", "-C", str(destination_dir), "config", key, value],
            dry_run=dry_run,
            check=True,
        )


def reset_dest_dir(destination_dir: Path, dry_run: bool) -> Path:
    """Resets staged and untracked changes strictly under destination_dir.

    Returns the enclosing git toplevel directory if it can be resolved, else
    destination_dir.
    """
    toplevel_res = subprocess.run(
        ["git", "-C", str(destination_dir), "rev-parse", "--show-toplevel"],
        capture_output=True,
        text=True,
        check=False,
    )
    repo_root = (
        Path(toplevel_res.stdout.strip()).resolve()
        if toplevel_res.returncode == 0 and toplevel_res.stdout.strip()
        else destination_dir
    )
    target_spec = "." if destination_dir == repo_root else str(destination_dir)

    run(
        ["git", "-C", str(repo_root), "reset", "HEAD", "--", target_spec],
        dry_run=dry_run,
    )
    tracked = subprocess.run(
        ["git", "-C", str(repo_root), "ls-files", "--", target_spec],
        capture_output=True,
        text=True,
        check=False,
    )
    if tracked.stdout.strip():
        run(
            ["git", "-C", str(repo_root), "checkout", "--", target_spec],
            dry_run=dry_run,
        )
    run(
        ["git", "-C", str(repo_root), "clean", "-fd", "--", target_spec],
        dry_run=dry_run,
    )
    return repo_root


def git_commit(bid, destination_dir, args):
    """Creates a Git commit with a message summarizing the netsim update.

    Args:
        bid: The Build ID (BID) of the netsim update.
        destination_dir: The git directory where we are going to commit
        args: An argparse.Namespace object containing additional arguments:
            - dest: The destination directory for the update.
            - dest_branch: The Gerrit destination branch for the upload.
            - branch: The go/ab branch to fetch builds from.
            - prefix: The prefix for the commit message.
            - targets: The target files for the update.
            - reviewers: The reviewers for the commit.
            - artifact: The artifact to commit.
    """
    # Append version info to the header
    commit_header = f"Update netsim to {bid}"
    versions = []
    if args.netsim_version:
        versions.append(f"Netsim {args.netsim_version}")

    versions_str = ", ".join(versions)
    if versions_str and args.canary_version:
        commit_header += f" ({versions_str} for Canary {args.canary_version})"
    elif versions_str:
        commit_header += f" ({versions_str})"

    # Add a commit_msg footer if buganizer_id is specified
    commit_footer = f"\nBug: {args.buganizer_id}" if args.buganizer_id else ""

    commit_msg = f"""

{commit_header}

This updates netsim with the artifacts from go/ab/{bid}.
You can recreate the commit by running:

```sh
            {sys.argv[0]} \\
            --bid {bid} \\
            --dest {args.dest} \\
            --dest-branch {args.dest_branch} \\
            --branch {args.branch} \\
            --prefix {args.prefix} \\
            --targets {args.targets} \\
            --re {args.reviewers} \\
            --artifact {args.artifact}
```
{commit_footer}
            """

    run(
        ["git", "-C", str(destination_dir), "commit", "-m", commit_msg],
        dry_run=args.dry_run,
        check=True,
    )


def get_bid(args):
    """Retrieves the Build ID (BID) and type to use for the netsim update.

    Args:
        args: An argparse.Namespace object containing the command-line arguments.

    Returns:
        A tuple containing the Build ID (str) and build type (str).
    """
    build_type = "submitted"
    bid = args.bid
    if bid:
        if bid.lower().startswith("p"):
            build_type = "pending"

    ab_client = AndroidBuildClient(args.token, build_type)
    if not bid:
        bid = ab_client.get_latest_build_id(args.branch, f"{args.prefix}_linux_x64")

    return bid, build_type


def obtain(
    args,
    bid: str,
    target: str,
    base_dir: Path,
    build_type: str,
    update_proto: bool = True,
):
    """Obtains a specified target for a given build and integrates it into a
    Git repository.

    Args:
        args: An argparse.Namespace object containing the following arguments:
            - token: The authentication token for the Android Build Client.
            - artifact: The artifact format string (to be formatted with bid and
              target).
            - prefix: The prefix for the build name.
        bid: The Build ID (BID) of the target to obtain.
        target: The name of the target to obtain.
        base_dir: The base directory where the netsim prebuilt should live.
        build_type: The build type ("submitted" or "pending").
        update_proto: Whether to refresh top-level base_dir/proto from this
            target archive.
    """
    logging.info("Obtaining target %s from build: %s", target, bid)
    ab_client = AndroidBuildClient(args.token, build_type)

    artifact = args.artifact.format(bid=bid, target=TARGET_MAP[target])

    dest = base_dir / TARGET_MAP[target]
    if dest.exists():
        logging.warning("Removing existing directory %s", dest)
        shutil.rmtree(dest)
        run(
            ["git", "-C", str(base_dir), "rm", "-rf", TARGET_MAP[target]],
            dry_run=args.dry_run,
        )

    dest.mkdir(parents=True, exist_ok=True)
    unzip_artifact(
        ab_client,
        dest,
        f"{args.prefix}_{target}",
        artifact,
        bid,
    )

    extracted_proto = dest / "proto"
    if extracted_proto.exists():
        if update_proto:
            proto_dest = base_dir / "proto"
            if proto_dest.exists():
                logging.warning("Removing existing directory %s", proto_dest)
                shutil.rmtree(proto_dest)
                run(
                    [
                        "git",
                        "-C",
                        str(base_dir),
                        "rm",
                        "-rf",
                        "--ignore-unmatch",
                        "proto",
                    ],
                    dry_run=args.dry_run,
                )
            shutil.move(str(extracted_proto), str(proto_dest))
            run(
                ["git", "-C", str(base_dir), "add", "proto"],
                dry_run=args.dry_run,
            )
        else:
            shutil.rmtree(extracted_proto)

    run(["git", "-C", str(base_dir), "add", TARGET_MAP[target]], dry_run=args.dry_run)


def find_repo_root(start_directory=Path(__file__).resolve()) -> Path:
    current_directory = Path(start_directory).resolve()

    while True:
        repo_directory = current_directory / ".repo"
        if repo_directory.is_dir():
            return current_directory

        # Move up one directory
        parent_directory = current_directory.parent

        # Check if we've reached the root directory
        if current_directory == parent_directory:
            return current_directory

        current_directory = parent_directory


def fetch_and_commit(args, bid, build_type, destination_dir):
    """Fetches artifacts, commits them, and uploads for review."""
    successful_obtains = 0
    targets = [t.strip() for t in args.targets.split(",") if t.strip()]
    for target in targets:
        try:
            obtain(
                args,
                bid,
                target,
                destination_dir,
                build_type,
                update_proto=(successful_obtains == 0),
            )
            successful_obtains += 1
        except Exception as e:
            logging.warning(
                "Failed to obtain target %s for build %s (Error: %s)",
                target,
                bid,
                e,
            )
            if build_type == "submitted":
                raise

    if build_type == "pending" and successful_obtains == 0:
        target_list = ", ".join(targets)
        raise ValueError(
            f"Could not obtain any of the targets ({target_list}) for "
            f"presubmit build {bid}"
        )

    # Only commit and upload if we actually got something.
    if successful_obtains > 0:
        git_commit(bid, destination_dir, args)

        logging.info("Created change.. Uploading to gerrit")
        run(
            [
                "repo",
                "upload",
                "-y",
                "--label",
                "Presubmit-Ready+1",
                f"--br=netsim-{bid}",
                f"--destination={args.dest_branch}",
                f"--re={args.reviewers}",
                f"--cc={args.cc}",
                str(destination_dir),
            ],
            dry_run=args.dry_run,
            cwd=destination_dir,
            check=True,
        )


def main():
    parser = argparse.ArgumentParser(
        formatter_class=CustomFormatter,
        description="""
        This tool can be used to fetch the latest netsim build and unzip it to the proper directory. The tool expects you to have
        ~/go/bin/oauth2l installed. You can find details on how to install this tool here: http://go/oauth2l



        Note: Token generation is only supported on glinux. For mac you will manually have to create a token on your glinux machine by running:

        ~/go/bin/oauth2l fetch --sso $USER@google.com androidbuild.internal
        """,
        epilog="""Examples:

        fetch-netsim --bid 11299776
        fetch-netsim --re foo@bar,bar@foo
        """,
    )
    parser.add_argument(
        "--dest",
        type=str,
        default=find_repo_root()
        / "prebuilts"
        / "android-emulator-build"
        / "common"
        / "netsim",
        help="Destination directory for the netsim prebuilt, usually this is in internal Android",
    )
    parser.add_argument(
        "--dest-branch",
        default="studio-main",
        type=str,
        help="Gerrit destination branch for the prebuilt upload",
    )
    parser.add_argument(
        "--token",
        type=str,
        help="Apiary OAuth2 token. If not set we will try to obtain one",
    )
    parser.add_argument(
        "--branch",
        default="git_main-netsim-dev",
        type=str,
        help="go/ab branch",
    )
    parser.add_argument(
        "--bid",
        type=str,
        help="Starting build id to check, or None to use the latest",
    )
    parser.add_argument(
        "--prefix",
        default="netsim",
        help="Target prefix. This is the bold header you see in go/ab",
    )

    parser.add_argument(
        "--targets",
        default="linux_x64,mac_x64,mac_aarch64,windows_x64",
        type=str,
        help="go/ab build target",
    )
    parser.add_argument(
        "--artifact",
        default="netsim-{target}-{bid}.zip",
        type=str,
        help="go/ab target artifact. The string {bid} will be replaced by the build id, and target by build_target. Usually no change is needed.",
    )
    parser.add_argument(
        "--re",
        default="formosa@google.com,schilit@google.com,bohu@google.com,jpcottin@google.com",
        dest="reviewers",
        type=str,
        help="Set of reviewers for the gerrit change that will be created.",
    )
    parser.add_argument(
        "--cc",
        default="jansene@google.com,shuohsu@google.com,formosa@google.com",
        dest="cc",
        type=str,
        help="Set of ccs for the gerrit change that will be created.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Dry run, only obtain artifacts, do not use git or repo.",
    )
    parser.add_argument(
        "-v",
        "--verbose",
        dest="verbose",
        default=False,
        action="store_true",
        help="Verbose logging",
    )
    parser.add_argument(
        "--buganizer-id",
        type=str,
        help="Include Buganizer ID in the gerrit commit description "
    )
    parser.add_argument(
        "--netsim-version",
        type=str,
        help="Include Netsim version in the gerrit commit description"
    )
    parser.add_argument(
        "--canary-version",
        type=str,
        help="Include target Canary version for Netsim distribution in the gerrit commit description"
    )

    args = parser.parse_args()

    lvl = logging.DEBUG if args.verbose else logging.INFO
    configure_logging(lvl)

    # Make sure we have a destination that works
    destination_dir = Path(args.dest).resolve()
    if destination_dir.exists() and not destination_dir.is_dir():
        logging.fatal("Destination %s exists and is not a directory", destination_dir)
        sys.exit(1)

    logging.info("Preparing %s", destination_dir)
    destination_dir.mkdir(parents=True, exist_ok=True)
    bid = None
    branch_prepared = False
    succeeded = False
    try:
        bid, build_type = get_bid(args)
        prepare_dest_branch(
            destination_dir,
            f"netsim-{bid}",
            args.dest_branch,
            args.dry_run,
        )
        branch_prepared = True
        fetch_and_commit(args, bid, build_type, destination_dir)
        succeeded = True
    except oauth2client.client.AccessTokenCredentialsError as err:
        logging.fatal(
            "Token failure. You might have to clear your cache with ~/go/bin/oauth2l reset. (%s)",
            err,
        )
        sys.exit(1)
    except (subprocess.CalledProcessError, ValueError) as err:
        logging.fatal("%s", err)
        sys.exit(1)
    finally:
        # Reset staged/untracked prebuilt changes inside destination_dir left by
        # a failed run so repo abandon can switch cleanly back to the manifest
        # revision without touching edits in sibling directories.
        abandon_cwd = destination_dir
        if branch_prepared and not succeeded and not args.dry_run:
            repo_root = reset_dest_dir(destination_dir, args.dry_run)
            if not destination_dir.exists():
                abandon_cwd = repo_root
        # Clean up repo branch if any
        if bid:
            run(
                ["repo", "abandon", f"netsim-{bid}", "."],
                dry_run=args.dry_run,
                cwd=abandon_cwd,
            )


if __name__ == "__main__":
    main()
