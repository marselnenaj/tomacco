"""Facts the documentation repeats stay in step with their source: the version
(CMakeLists.txt), the operation count (assets/operations.json), the Rust and Qt
minimums for a build (Cargo.toml, CMakeLists.txt), the desktop languages
(i18n/) and the tomaccoctl flags (docs/tomaccoctl.1, kept in step with --help).
CHANGELOG.md is history and is not checked; the generated reference has its own test."""
import json
import re
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import tomacco_i18n  # noqa: E402

# The desktop languages the guides may list by name: the registry's complete ones (i18n/languages.json).
LANGUAGES = {language.code: language.english_name for language in tomacco_i18n.load_registry().languages if language.complete}


def read(path):
    return (ROOT / path).read_text(encoding="utf-8")


def flat(path):
    return " ".join(read(path).split())


def guides():
    """The tracked Markdown a reader follows: README, CONTRIBUTING, docs/, examples/ and the
    agent skill, without the changelog and the generated reference."""
    listed = subprocess.run(["git", "-C", str(ROOT), "ls-files", "--", "*.md"], capture_output=True, text=True).stdout.split()
    if not listed:
        listed = [str(path.relative_to(ROOT)) for path in ROOT.glob("**/*.md") if "target" not in path.parts]
    return sorted(path for path in listed
                  if (path in ("README.md", "CONTRIBUTING.md") or path.startswith(("docs/", "examples/", "integrations/agent-skill/")))
                  and not path.startswith(("docs/reference/", "integrations/agent-skill/tomacco/references/"))
                  and (ROOT / path).is_file())


def version():
    return re.search(r"project\(\s*Tomacco\s+VERSION\s+([0-9.]+)", read("CMakeLists.txt")).group(1)


class ConsistencyTests(unittest.TestCase):
    longMessage = False

    def test_the_version_is_the_one_cmake_builds(self):
        current = version()
        self.assertEqual(re.search(r'^version = "([^"]+)"', read("Cargo.toml"), re.M).group(1), current, "Cargo.toml")
        readme = flat("README.md")
        self.assertTrue(f"badge/version-{current}-" in readme and f'alt="Version {current}"' in readme,
                        "README.md: the version badge is not " + current)
        tested = re.search(r"Tomacco (\d+\.\d+\.\d+) was developed and tested", readme)
        self.assertTrue(tested and tested.group(1) == current, "README.md: the tested version is not " + current)
        described = re.search(r"These guides describe version (\d+\.\d+\.\d+)", flat("docs/README.md"))
        self.assertTrue(described and described.group(1) == current, "docs/README.md: the version is not " + current)
        title = re.match(r"# Tomacco (\S+)", read("docs/RELEASE_NOTES.md"))
        self.assertTrue(title and title.group(1) == current, "docs/RELEASE_NOTES.md is not about " + current)
        for path in ("docs/getting-started.md", "docs/building.md"):
            for named in re.findall(r"tomacco-(\d+\.\d+\.\d+)-Linux", read(path)):
                self.assertEqual(named, current, f"{path} shows the package of {named}")

    def test_every_operation_count_is_the_schema_count(self):
        count = len(json.loads(read("assets/operations.json")))
        patterns = (r"\b(\d+) typed operations", r"[Oo]f the (\d+) operations", r"\b(\d+) in all\b",
                    r"\b(\d+) operations in all\b", r"API of (\d+) operations")
        found = 0
        for path in guides():
            # The release notes describe the last release, whose count can be
            # lower until the next release rewrites them.
            if path.endswith("RELEASE_NOTES.md"):
                continue
            document = flat(path)
            for pattern in patterns:
                for number in re.findall(pattern, document):
                    found += 1
                    self.assertEqual(int(number), count, f"{path} says {number} operations; the schema has {count}")
        self.assertTrue(found >= 3, "the operation counts this test checks are gone")

    def test_release_notes_supply_the_desktop_whats_new_sheet(self):
        # Backend::releaseHighlights reads this exact section. Check the source
        # directly: an older installed document must not mask a broken release.
        highlights = re.search(r"^## Highlights\s*\n(.*?)(?=^## |\Z)",
                               read("docs/RELEASE_NOTES.md"), re.M | re.S)
        self.assertIsNotNone(highlights, "release notes have no desktop highlights section")
        self.assertTrue(highlights.group(1).strip().startswith("- "),
                        "the desktop expects nonempty bullet highlights")

    def test_the_build_minimums_are_the_ones_the_build_enforces(self):
        rust = re.search(r'^rust-version = "([^"]+)"', read("Cargo.toml"), re.M).group(1)
        qt = re.search(r"find_package\(Qt6 (\S+) REQUIRED", read("CMakeLists.txt")).group(1)
        guide = flat("docs/getting-started.md")
        rusts = re.findall(r"Rust/Cargo (\d+\.\d+) or newer", guide) + re.findall(r"`cargo --version` is older than (\d+\.\d+)", guide)
        self.assertTrue(len(rusts) >= 2, "docs/getting-started.md no longer names the Rust minimum")
        self.assertEqual(set(rusts), {rust}, f"docs/getting-started.md names Rust {rusts}; Cargo.toml needs {rust}")
        qts = re.findall(r"you need Qt (\d+\.\d+) or newer", guide) + re.findall(r"Distributions with Qt (\d+\.\d+) or newer", guide)
        self.assertTrue(len(qts) >= 2, "docs/getting-started.md no longer names the Qt minimum")
        self.assertEqual(set(qts), {qt}, f"docs/getting-started.md names Qt {qts}; CMakeLists.txt needs {qt}")

    def test_guides_do_not_hardcode_the_language_list(self):
        """The interface languages come from i18n/languages.json and i18n/COVERAGE.md; a guide that names them
        in prose goes stale with every language added, so none may."""
        self.assertTrue(len(LANGUAGES) >= 5)
        for path in guides():
            text = flat(path)
            for match in re.finditer(r"English(?:, [A-Z][a-z]+)*,? and [A-Z][a-z]+", text):
                context = text[max(0, match.start() - 80):match.end()]
                if "layout" in context or "keyboard" in context:
                    continue  # the virtual iPhone's keyboard layouts, not the desktop's languages
                self.fail(f"{path}: {match.group(0)!r} hardcodes the interface languages; point at i18n/COVERAGE.md instead")
        for path in ("README.md", "docs/desktop.md", "docs/building.md", "CONTRIBUTING.md"):
            self.assertIn("i18n/COVERAGE.md", read(path), f"{path} no longer points at the coverage report")

    def test_every_tomaccoctl_flag_a_guide_shows_exists(self):
        manual = read("docs/tomaccoctl.1").replace("\\-", "-")
        for path in guides():
            for line in read(path).splitlines():
                for command in re.findall(r"tomaccoctl (?:[a-z]+)(?: [^`'|]*?)?((?: --[a-z][a-z-]*)+)", line):
                    for flag in command.split():
                        self.assertIn(flag, manual, f"{path}: tomaccoctl has no flag {flag}")

    def test_public_docs_contain_no_local_paths_private_ips_or_internal_snapshots(self):
        """Public docs must not leak workstation home paths, Tailscale/RFC6598 IPs,
        or internal agent progress/review JSON snapshots."""
        allowed_home_users = {"me", "you", "user", "tomacco", "builder", "dev", "alice", "bob", "ubuntu", "runner"}
        allowed_macos_users = {"me", "you", "user", "dev", "alice", "bob", "build"}
        listed = subprocess.run(
            ["git", "-C", str(ROOT), "ls-files", "--", "docs", "README.md", "CONTRIBUTING.md", "SECURITY.md"],
            capture_output=True, text=True, check=False,
        ).stdout.splitlines()
        if not listed:
            listed = [
                str(fp.relative_to(ROOT))
                for fp in [ROOT / "README.md", ROOT / "CONTRIBUTING.md", ROOT / "SECURITY.md", *(ROOT / "docs").rglob("*")]
                if fp.is_file()
            ]
        home_re = re.compile(r"/home/([A-Za-z0-9._-]+)")
        macos_re = re.compile(r"/Users/([A-Za-z0-9._-]+)")
        rfc6598_re = re.compile(r"\b100\.(?:6[4-9]|[7-9][0-9]|1[01][0-9]|12[0-7])\.\d{1,3}\.\d{1,3}\b")
        problems = []
        for rel in sorted(listed):
            if rel.startswith("docs/flows/") or (rel.startswith("docs/") and rel.endswith("-progress.json")):
                problems.append(f"{rel}: internal agent progress/flow snapshot must not be tracked in public docs")
                continue
            full = ROOT / rel
            if not full.is_file() or full.suffix.lower() in {".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg", ".pdf", ".ttf"}:
                continue
            text = full.read_text(encoding="utf-8", errors="replace")
            for lineno, line in enumerate(text.splitlines(), 1):
                for m in home_re.finditer(line):
                    if m.group(1) not in allowed_home_users:
                        problems.append(f"{rel}:{lineno}: leaks local path {m.group(0)}")
                for m in macos_re.finditer(line):
                    if m.group(1) not in allowed_macos_users:
                        problems.append(f"{rel}:{lineno}: leaks local macOS path {m.group(0)}")
                for m in rfc6598_re.finditer(line):
                    problems.append(f"{rel}:{lineno}: leaks RFC6598/Tailscale IP {m.group(0)}")
        self.assertEqual(problems, [], "\n".join(problems))


if __name__ == "__main__":
    unittest.main()
