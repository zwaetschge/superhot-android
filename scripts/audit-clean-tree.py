#!/usr/bin/env python3
"""Pre-release clean-tree audit: ensures zero copyrighted game files, binaries, keys, or private hostnames."""
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))

FORBIDDEN_EXTS = {
    ".apk", ".aab", ".so", ".dll", ".exe", ".a", ".o", ".keystore", ".jks",
    ".p12", ".assets", ".ress", ".resource", ".pak", ".asar",
}
FORBIDDEN_NAMES = {
    "unityplayer.so", "superhot.x86_64", "assembly-csharp.dll",
    "globalgamemanagers", "local.properties",
}
PRIVATE_PATTERNS = [
    re.compile(r"\b192\.168\.\d+\.\d+\b"),
    re.compile(r"\b10\.\d+\.\d+\.\d+\b"),
    re.compile(r"plum-geekom", re.IGNORECASE),
    re.compile(r"zwaetschge-webui", re.IGNORECASE),
    re.compile(r"/mnt/user/Roms", re.IGNORECASE),
    re.compile(r"/mnt/unraid/Roms", re.IGNORECASE),
    re.compile(r"ghp_[A-Za-z0-9]{20,}"),
    re.compile(r"github_pat_[A-Za-z0-9_]{20,}"),
    re.compile(r"BEGIN (RSA |EC |OPENSSH )?PRIVATE KEY"),
]

# Allowed Gradle wrapper jar
ALLOWED_FILES = {
    "android/gradle/wrapper/gradle-wrapper.jar",
}


def tracked_files():
    out = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT)
    return [p for p in out.decode("utf-8").split("\0") if p]


def main() -> int:
    findings = []
    files = tracked_files()
    for rel in files:
        if rel in ALLOWED_FILES:
            continue
        full = os.path.join(ROOT, rel)
        if not os.path.isfile(full):
            continue
        low = rel.lower()
        base = os.path.basename(low)
        _, ext = os.path.splitext(low)
        if ext in FORBIDDEN_EXTS:
            findings.append(f"FORBIDDEN EXT: {rel}")
        if base in FORBIDDEN_NAMES:
            findings.append(f"FORBIDDEN FILE: {rel}")
        if low.startswith(("third_party/", "build/", "out/", "work/", "ref/")):
            findings.append(f"IGNORED DIR TRACKED: {rel}")

        size = os.path.getsize(full)
        if size > 2 * 1024 * 1024 and not low.endswith(".png"):
            findings.append(f"LARGE TRACKED FILE ({size} B): {rel}")

        if not low.endswith((".png", ".jpg", ".jpeg", ".webp", ".gif", ".jar")):
            try:
                text = open(full, "r", encoding="utf-8", errors="ignore").read()
                for pat in PRIVATE_PATTERNS:
                    if pat.search(text):
                        # Ignore audit script itself
                        if rel == "scripts/audit-clean-tree.py":
                            continue
                        findings.append(f"PRIVATE PATTERN ({pat.pattern}): {rel}")
            except OSError as e:
                findings.append(f"UNREADABLE: {rel}: {e}")

    if findings:
        print("AUDIT FAILED:")
        for f in findings:
            print("  -", f)
        return 1
    print(f"AUDIT PASSED: {len(files)} tracked files checked, 0 findings.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
