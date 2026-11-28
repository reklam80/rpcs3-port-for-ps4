#!/usr/bin/env python3
"""Source, dependency and output checks for the RPCS3 PS4 CI build. Standard library only.

Run with: python -I .github/ci/ci_tool.py <command> ...
Every check fails closed: the process exits non-zero and the workflow stops.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import urllib.request
from pathlib import Path

LOCK = Path(__file__).resolve().parent / "deps.lock.json"
BUILT_TREES = ("rpcs3-ps4", "orbis-compat")
CONTENT_ID_PKG_FIELDS = {"title_id": "RPCS30010", "llvm_enabled": True}


# Never allowed inside a package: diagnostic switches that change what the app does on the console
FORBIDDEN_PACKAGE_FILES = ("thread-limit-probe.flag",)


class CheckError(Exception):
    pass


def require(condition, message):
    if not condition:
        raise CheckError(message)


def load_lock():
    return json.loads(LOCK.read_text(encoding="utf-8"))


def git(directory, *args, env=None):
    result = subprocess.run(["git", "-C", str(directory), *args], capture_output=True, text=True,
                            encoding="utf-8", env={**os.environ, **(env or {})})
    require(result.returncode == 0, f"git {' '.join(args)} failed in {directory}: {result.stderr.strip()}")
    return result.stdout.strip()


def sha256_file(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def lines(text):
    return [line for line in text.splitlines() if line]


def verify_source(workspace, variant):
    """The checkout is the pinned v0.40 source plus only the changes the variant allows."""
    lock = load_lock()
    source = lock["source"]
    base = source["base_commit"]
    require(git(workspace, "rev-parse", f"{base}^{{tree}}") == source["base_tree"], "base commit tree differs")
    git(workspace, "merge-base", "--is-ancestor", base, "HEAD")
    require(not git(workspace, "status", "--porcelain", "--untracked-files=all"), "checkout is not clean")
    for path, blob in source["license_blob"].items():
        require(git(workspace, "rev-parse", f"HEAD:{path}") == blob, f"{path} was changed")
    changed = lines(git(workspace, "diff", "--name-only", "--no-renames", base, "HEAD"))
    outside = [path for path in changed if not path.startswith(".github/")]
    if variant == "reference":
        require(not outside, f"reference build may only add .github/: {outside}")
        for name, tree in source["trees"].items():
            require(git(workspace, "rev-parse", f"HEAD:{name}") == tree, f"{name} tree differs from v0.40")
    else:
        allowed = set(lock["safety_allowed_paths"])
        require(allowed, "safety_allowed_paths is empty: the safety changes have not been approved")
        require(outside, "safety build contains no source change")
        extra = sorted(set(outside) - allowed)
        require(not extra, f"safety build changes files outside the approved list: {extra}")
    pin = git(workspace, "ls-tree", "HEAD", "rpcs3-ps4/3rdparty/llvm/llvm").split()
    require(len(pin) >= 3 and pin[2] == source["llvm_submodule_pin"], "LLVM submodule pin differs")
    for name in BUILT_TREES:
        print(f"PASS tree {name} {git(workspace, 'rev-parse', f'HEAD:{name}')}")
    print(f"PASS source verified: variant={variant} head={git(workspace, 'rev-parse', 'HEAD')} changed={changed}")


def check_archive(entry, path):
    require(path.stat().st_size == entry["size"], f"{entry['name']}: size {path.stat().st_size} != {entry['size']}")
    digest = sha256_file(path)
    require(digest == entry["sha256"], f"{entry['name']}: SHA-256 {digest} != {entry['sha256']}")


def archive_path(entry, workspace, tools):
    root = {"workspace": Path(workspace), "tools": Path(tools)}[entry["dest_root"]]
    return root / entry["dest"]


def fetch(workspace, tools):
    for entry in load_lock()["archives"]:
        require(entry["url"].startswith("https://"), f"{entry['name']}: URL is not https")
        target = archive_path(entry, workspace, tools)
        target.parent.mkdir(parents=True, exist_ok=True)
        require(not target.exists(), f"{entry['name']}: {target} already exists")
        partial = target.with_name(target.name + ".part")
        request = urllib.request.Request(entry["url"], headers={"User-Agent": "rpcs3-ps4-ci"})
        with urllib.request.urlopen(request, timeout=300) as response, partial.open("wb") as output:
            shutil.copyfileobj(response, output, 1024 * 1024)
        check_archive(entry, partial)
        partial.replace(target)
        print(f"PASS archive {entry['name']} size={entry['size']} sha256={entry['sha256']}")


def git_deps(workspace):
    # credential.interactive/sslBackend match what the v0.40 scripts use on Windows
    options = ["-c", "credential.interactive=never"]
    if os.name == "nt":
        options += ["-c", "http.sslBackend=openssl"]
    for entry in load_lock()["git"]:
        target = Path(workspace) / entry["dest"]
        require(not target.exists(), f"{entry['name']}: {target} already exists")
        command = ["git", *options, "clone"]
        if entry["tag"]:
            command += ["--depth", "1", "--branch", entry["tag"]]
        subprocess.run([*command, entry["url"], str(target)], check=True)
        if not entry["tag"]:
            git(target, "checkout", "--detach", entry["commit"])
        head = git(target, "rev-parse", "HEAD")
        require(head == entry["commit"], f"{entry['name']}: HEAD {head} != {entry['commit']}")
        print(f"PASS git {entry['name']} {head}")


def synth_git(workspace):
    """v0.40 scripts expect rpcs3-ps4/ to be a git work tree that records the LLVM gitlink (BUILDING.md step 3).

    The commit is deterministic and names the real source commit, so the git_head in the package manifest
    can be traced back.
    """
    workspace = Path(workspace)
    repo = workspace / "rpcs3-ps4"
    require(not (repo / ".git").exists(), "rpcs3-ps4/.git already exists")
    head = git(workspace, "rev-parse", "HEAD")
    date = git(workspace, "show", "-s", "--format=%cI", "HEAD")
    pin = load_lock()["source"]["llvm_submodule_pin"]
    identity = {"GIT_AUTHOR_NAME": "rpcs3-ps4-ci", "GIT_AUTHOR_EMAIL": "ci@invalid",
                "GIT_COMMITTER_NAME": "rpcs3-ps4-ci", "GIT_COMMITTER_EMAIL": "ci@invalid",
                "GIT_AUTHOR_DATE": date, "GIT_COMMITTER_DATE": date}
    git(repo, "init", "--quiet")
    git(repo, "update-index", "--add", "--cacheinfo", f"160000,{pin},3rdparty/llvm/llvm")
    git(repo, "-c", "commit.gpgsign=false", "commit", "--quiet", "--allow-empty", "-m",
        f"LLVM pin for native build; source commit {head}", env=identity)
    print(f"synthetic commit {git(repo, 'rev-parse', 'HEAD')} for source {head}")


def tree_state(workspace):
    """Real state of the built trees against the checked-out commit (ignored build output excluded)."""
    modified = lines(git(workspace, "diff", "--name-only", "--no-renames", "HEAD", "--", *BUILT_TREES))
    untracked = lines(git(workspace, "ls-files", "--others", "--exclude-standard", "--", *BUILT_TREES))
    return modified, untracked


def tool_version(*command):
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError) as error:
        return f"unavailable: {type(error).__name__}"
    return (result.stdout or result.stderr).strip()


def exactly_one(directory, pattern):
    found = sorted(Path(directory).glob(pattern))
    require(len(found) == 1, f"expected exactly one {pattern} in {directory}, found {len(found)}")
    return found[0]


def check_package_files(port):
    """No forbidden file in the staged tree, in the package project or in the files read back from the PKG.

    package-native.ps1 extracts the built PKG into .build-native-package/verify-<stamp>/; that folder is the
    package's real content. Missing folders fail the check.
    """
    work = Path(port) / ".build-native-package"
    stage = work / "stage"
    extracted = sorted(work.glob("verify-*"))
    require(stage.is_dir(), "package stage folder is missing: contents cannot be checked")
    require(len(extracted) == 1 and (extracted[0] / "uroot" / "eboot.bin").is_file(),
            "extracted package folder is missing or ambiguous: contents cannot be checked")
    names = [path for root in (stage, extracted[0]) for path in root.rglob("*")]
    found = sorted(str(path.relative_to(work)) for path in names if path.name.lower() in FORBIDDEN_PACKAGE_FILES)
    require(not found, f"forbidden file in the package: {found}")
    project = stage / "native.gp4"
    require(project.is_file(), "package project native.gp4 is missing")
    text = project.read_text(encoding="utf-8-sig").lower()
    listed = [name for name in FORBIDDEN_PACKAGE_FILES if name in text]
    require(not listed, f"forbidden file listed in native.gp4: {listed}")
    files = sum(1 for path in (extracted[0] / "uroot").rglob("*") if path.is_file())
    print(f"PASS package contents: {files} files read back, none of {list(FORBIDDEN_PACKAGE_FILES)}")
    return {"forbidden": list(FORBIDDEN_PACKAGE_FILES), "found": [], "files_read_back": files}


def manifest(workspace, tools, variant):
    lock = load_lock()
    workspace = Path(workspace)
    port = workspace / "rpcs3-ps4" / "ps4-port"
    dist = port / "dist"

    modified, untracked = tree_state(workspace)
    require(not modified, f"tracked source files changed during the build: {modified}")

    package = exactly_one(dist, "*.pkg")
    digest_file = exactly_one(dist, "*.pkg.sha256")
    upstream_path = exactly_one(dist, "build-manifest-*.json")
    upstream = json.loads(upstream_path.read_text(encoding="utf-8-sig"))
    package_sha = sha256_file(package)
    recorded = digest_file.read_text(encoding="utf-8-sig").split()
    require(len(recorded) == 2 and recorded[0].lower() == package_sha and recorded[1] == package.name,
            "PKG does not match its .sha256 file")
    for key, expected in {**CONTENT_ID_PKG_FIELDS, "app_version": lock["version"]}.items():
        require(upstream.get(key) == expected, f"manifest {key}={upstream.get(key)!r}, expected {expected!r}")
    synthetic = git(workspace / "rpcs3-ps4", "rev-parse", "HEAD")
    require(upstream.get("git_head") == synthetic, "manifest git_head is not the synthetic build commit")

    if variant == "safety":
        # The safety branch measures local_changes in package-native.ps1: it must agree with the state seen here
        require(upstream.get("local_changes") is bool(modified or untracked),
                f"manifest local_changes={upstream.get('local_changes')!r} differs from the measured source state")
    package_files = check_package_files(port)
    elf = port / ".build-abi" / "ps4-port" / "rpcs3_ps4.elf"
    eboot = port / ".build-native-package" / "stage" / "eboot.bin"
    outputs = {}
    for label, path in (("pkg", package), ("elf", elf), ("eboot", eboot)):
        require(path.is_file(), f"missing output {path}")
        outputs[label] = {"file": path.name, "size": path.stat().st_size, "sha256": sha256_file(path)}
    require(outputs["elf"]["sha256"] == str(upstream.get("elf_sha256", "")).lower(), "ELF hash differs from manifest")
    require(outputs["eboot"]["sha256"] == str(upstream.get("eboot_sha256", "")).lower(),
            "EBOOT hash differs from manifest")

    for entry in lock["archives"]:
        check_archive(entry, archive_path(entry, workspace, tools))
    git_state = {}
    for entry in lock["git"] + lock["git_by_upstream_script"]:
        head = git(workspace / entry["dest"], "rev-parse", "HEAD")
        require(head == entry["commit"], f"{entry['name']}: HEAD {head} != {entry['commit']}")
        git_state[entry["name"]] = head

    base = lock["source"]["base_commit"]
    llvm_bin = os.environ.get("RPCS3_PS4_LLVM_BIN", "")
    environment = os.environ.get
    provenance = {
        "schema": 1,
        "variant": variant,
        "source": {
            "upstream": lock["source"]["upstream"],
            "base_commit": base,
            "built_commit": git(workspace, "rev-parse", "HEAD"),
            "built_tree": git(workspace, "rev-parse", "HEAD^{tree}"),
            "trees": {name: git(workspace, "rev-parse", f"HEAD:{name}") for name in BUILT_TREES},
            "changed_since_base": lines(git(workspace, "diff", "--name-only", "--no-renames", base, "HEAD")),
            "synthetic_git_head": synthetic,
            "llvm_submodule_pin": lock["source"]["llvm_submodule_pin"],
        },
        # The v0.40 packaging script writes local_changes=true unconditionally (the safety branch measures it);
        # these are the values measured here.
        "local_changes": bool(modified),
        "untracked_files": untracked,
        "dependencies": {"archives": lock["archives"], "git": git_state, "actions": lock["actions"]},
        "tools": {
            "cmake": tool_version("cmake", "--version"),
            "ninja": tool_version("ninja", "--version"),
            "python": sys.version.split()[0],
            "git": tool_version("git", "--version"),
            "clang": tool_version(str(Path(llvm_bin) / "clang"), "--version") if llvm_bin else "unavailable",
            "dotnet_runtimes": tool_version("dotnet", "--list-runtimes"),
        },
        "runner": {key: environment(key, "") for key in ("ImageOS", "ImageVersion", "RUNNER_OS", "RUNNER_ARCH")},
        "workflow": {key: environment(key, "") for key in
                     ("GITHUB_REPOSITORY", "GITHUB_REF", "GITHUB_SHA", "GITHUB_RUN_ID", "GITHUB_RUN_ATTEMPT",
                      "GITHUB_WORKFLOW_SHA")},
        "outputs": outputs,
        "package_content_check": package_files,
        "license": "GPL-2.0; see LICENSE and THIRD_PARTY_NOTICES.md",
        "status": "Build and package validation only; PS4 execution and game compatibility unverified",
    }
    require(provenance["workflow"]["GITHUB_SHA"] in ("", provenance["source"]["built_commit"]),
            "checked-out commit differs from GITHUB_SHA")

    (dist / "provenance.json").write_text(json.dumps(provenance, indent=2) + "\n", encoding="utf-8")
    full = dist / ("full-" + upstream_path.name)
    full.write_text(json.dumps({**upstream, "local_changes": bool(modified), "provenance": provenance}, indent=2) + "\n",
                    encoding="utf-8")
    for name in ("LICENSE", "THIRD_PARTY_NOTICES.md", "README.md"):
        shutil.copyfile(workspace / name, dist / name)
    listed = sorted(path for path in dist.iterdir() if path.is_file() and path.name != "SHA256SUMS")
    (dist / "SHA256SUMS").write_text("".join(f"{sha256_file(path)}  {path.name}\n" for path in listed),
                                     encoding="utf-8", newline="\n")
    print(f"PASS manifest: title_id={upstream['title_id']} app_version={upstream['app_version']} local_changes=false")
    for label, value in outputs.items():
        print(f"PASS output {label} size={value['size']} sha256={value['sha256']}")
    print(f"PASS provenance written to {dist}; PKG SHA-256 {package_sha}")
    if untracked:
        print(f"::warning::WARN {len(untracked)} untracked file(s) in the built trees, listed in provenance.json")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name, needs in (("verify-source", ("workspace", "variant")), ("fetch", ("workspace", "tools")),
                        ("git-deps", ("workspace",)), ("synth-git", ("workspace",)),
                        ("manifest", ("workspace", "tools", "variant"))):
        command = commands.add_parser(name)
        for option in needs:
            extra = {"choices": ("reference", "safety")} if option == "variant" else {}
            command.add_argument(f"--{option}", required=True, **extra)
    args = vars(parser.parse_args(argv))
    name = args.pop("command")
    try:
        {"verify-source": verify_source, "fetch": fetch, "git-deps": git_deps, "synth-git": synth_git,
         "manifest": manifest}[name](**args)
    except CheckError as error:
        print(f"::error::FAIL {error}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
