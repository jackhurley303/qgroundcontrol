"""Tests for check_pr_routing.py — the read-only PR routing pre-flight."""

from __future__ import annotations

import dataclasses
import subprocess

import derive_pr_branch
import pytest
from check_pr_routing import (
    _DEFERRED_ROUTING,
    _MAINLINE_ONLY,
    _ROUTING_EXEMPT,
    _SHARED_BY_DECISION,
    _is_covered,
    _mainline_covered_paths,
    apply_doc_rewrites,
    check_shared_paths,
    check_worktree,
    rewrites_for,
    unstacked_shared_paths,
)
from derive_pr_branch import (
    CONVENTIONAL_SUBJECT,
    MAX_SUBJECT_LENGTH,
    SPECS,
    PRSpec,
    _commit_in_groups,
    commit_message,
)


class TestIsCovered:
    def test_exact_path_is_covered(self):
        assert _is_covered("src/Vehicle/Vehicle.h", ("src/Vehicle/Vehicle.h",))

    def test_file_under_a_covered_directory_is_covered(self):
        assert _is_covered("src/PluginSystem/QGCPluginManager.cc", ("src/PluginSystem",))

    def test_unrelated_path_is_not_covered(self):
        assert not _is_covered("src/FlyView/FlyView.qml", ("src/PluginSystem",))

    def test_sibling_sharing_a_name_prefix_is_not_covered(self):
        """`src/PluginSystemExtra` must not be swallowed by `src/PluginSystem`.

        The guard is the trailing slash in the startswith; drop it and an unrouted
        sibling directory silently reports as covered.
        """
        assert not _is_covered("src/PluginSystemExtra/Thing.cc", ("src/PluginSystem",))

    def test_covered_directory_itself_is_covered(self):
        assert _is_covered("src/PluginSystem", ("src/PluginSystem",))


class TestCoveredPaths:
    def test_union_spans_every_spec(self):
        covered = _mainline_covered_paths()
        for spec in SPECS.values():
            for path in spec.include_paths + spec.patch_paths:
                assert path in covered

    def test_harness_itself_is_exempt_not_covered(self):
        """The derivation tooling is fork-only; no spec should ever carry it."""
        covered = _mainline_covered_paths()
        for path in _ROUTING_EXEMPT:
            assert path not in covered

    def test_this_test_file_is_seam_exempt(self):
        """It uses a real base-app path as fixture data, so it names a seam token.

        Without the exemption `check_seam_consumers` reads that mention as an unrouted
        base-app consumer — a false positive this file provably triggers.
        """
        assert "QGCPluginManager" in __import__("pathlib").Path(__file__).read_text()
        assert "tools/tests/test_check_pr_routing.py" in SPECS["plugin-sdk"].seam_exempt


class TestDocRewrites:
    REWRITES = (("names qdrive here", "names nothing here"), ("second qdrive", "second plugin"))

    def test_applies_every_rewrite_in_order(self):
        text = "line names qdrive here\nline second qdrive\n"
        assert (
            apply_doc_rewrites(text, self.REWRITES)
            == "line names nothing here\nline second plugin\n"
        )

    def test_no_rewrites_leaves_text_untouched(self):
        assert apply_doc_rewrites("unchanged", ()) == "unchanged"

    def test_rewrites_for_returns_empty_when_path_has_none(self):
        spec = next(iter(SPECS.values()))
        assert rewrites_for(spec, "path/that/has/no/rewrite.md") == ()

    def test_rewrites_for_finds_a_real_configured_path(self):
        spec = SPECS["plugin-sdk"]
        path, expected = spec.doc_rewrites[0]
        assert rewrites_for(spec, path) == expected


class TestSpecInvariants:
    def test_every_spec_shares_one_mainline_ref(self):
        """main() refuses to guess when specs disagree — keep them agreeing."""
        assert len({spec.mainline_ref for spec in SPECS.values()}) == 1

    def test_every_doc_rewrite_target_is_also_included(self):
        """Mirrors PRSpec.__post_init__ — a rewrite outside include_paths is skipped."""
        for spec in SPECS.values():
            for path, _ in spec.doc_rewrites:
                assert _is_covered(path, spec.include_paths)


class TestRegressionRoutingGap:
    def test_dropping_a_ci_invoked_script_leaves_it_uncovered(self):
        """The real 2026-08-15 defect: a script macos.yml calls, absent from the spec.

        Guards the specific hole that shipped a derived branch whose CI step invoked
        tools/check_plugin_ui_contract.py with no such file on the branch.
        """
        spec = SPECS["plugin-sdk"]
        assert _is_covered("tools/check_plugin_ui_contract.py", spec.include_paths)

        # commit_groups must be stripped in step with include_paths — PRSpec asserts the two
        # agree, which is the same discipline this test is describing: dropping a path means
        # dropping it from the commit that tells its story too.
        stripped = dataclasses.replace(
            spec,
            include_paths=tuple(
                p for p in spec.include_paths if "check_plugin_ui_contract" not in p
            ),
            commit_groups=tuple(
                (subject, tuple(p for p in paths if "check_plugin_ui_contract" not in p))
                for subject, paths in spec.commit_groups
            ),
        )
        assert not _is_covered("tools/check_plugin_ui_contract.py", stripped.include_paths)


class TestExemptionLists:
    def test_no_path_is_both_exempt_and_covered(self):
        """A path in two places has two answers; the audit would report the wrong one."""
        covered = _mainline_covered_paths()
        for path in _MAINLINE_ONLY + tuple(_DEFERRED_ROUTING):
            assert not _is_covered(path, covered), f"{path} is both exempt and routed"

    def test_exemption_lists_are_disjoint(self):
        assert not set(_ROUTING_EXEMPT) & set(_MAINLINE_ONLY)
        assert not set(_ROUTING_EXEMPT) & set(_DEFERRED_ROUTING)
        assert not set(_MAINLINE_ONLY) & set(_DEFERRED_ROUTING)

    def test_every_deferred_path_records_a_reason(self):
        """Deferred means 'decided, not yet specced' — without the why it is just a hole."""
        for path, reason in _DEFERRED_ROUTING.items():
            assert reason.strip(), f"{path} is deferred with no recorded reason"


class TestConventionalPattern:
    @pytest.mark.parametrize(
        "subject",
        [
            "feat(PluginSDK): add a thing",
            "fix: guard a null",
            "chore(tools): stack PR specs",
            "refactor(Comms)!: drop the old seam",
        ],
    )
    def test_matches_conventional_subjects(self, subject):
        assert CONVENTIONAL_SUBJECT.match(subject)

    @pytest.mark.parametrize(
        "subject",
        [
            "Add runtime plugin infrastructure",
            "Bump qdrive: archive enable/disable correctness plan",
            "feature: not a real type",
            "feat missing the colon",
        ],
    )
    def test_rejects_plain_subjects(self, subject):
        assert not CONVENTIONAL_SUBJECT.match(subject)

    def test_bump_prefix_is_not_mistaken_for_a_scope(self):
        """'Bump qdrive: ...' is the fork's commonest mainline subject and ends in a colon.

        A looser pattern (anything before a colon) reads it as conventional, so a spec
        could declare one and ship it to a PR branch that CONTRIBUTING then rejects.
        """
        assert not CONVENTIONAL_SUBJECT.match("Bump qdrive: QL1 teardown contract implemented")


class TestUpstreamRefAgreement:
    def test_every_spec_agrees_on_upstream_ref(self):
        """`check_style` picks one upstream_ref off the spec set; disagreement would make
        which one it gets depend on dict ordering."""
        assert len({spec.upstream_ref for spec in SPECS.values()}) == 1


class TestSubjectsAreUpstreamReady:
    """.github/CONTRIBUTING.md requires Conventional Commits on every commit in a PR.

    Everything the fork submits is derived from a spec, so these asserts are the whole of
    its compliance: they stand between a spec and a PR that breaches CONTRIBUTING on
    arrival. Mainline subjects are unconstrained because those commits are not in a PR —
    only their content is, re-committed under the spec's subject. The old `Derive <branch>
    from <ref>` subject shipped on every derived branch and satisfied no requirement
    upstream states.
    """

    def test_every_spec_emits_only_conventional_subjects(self):
        for name, spec in SPECS.items():
            subjects = (
                [spec.commit_subject] if spec.commit_subject else [s for s, _ in spec.commit_groups]
            )
            assert subjects, f"{name} declares no commit message at all"
            for subject in subjects:
                assert CONVENTIONAL_SUBJECT.match(subject), f"{name}: {subject!r}"

    def test_every_subject_fits_the_length_cap(self):
        for name, spec in SPECS.items():
            for subject in [spec.commit_subject, *(s for s, _ in spec.commit_groups)]:
                if subject:
                    assert len(subject) <= MAX_SUBJECT_LENGTH, f"{name}: {len(subject)}"

    def test_a_plain_subject_is_rejected(self):
        with pytest.raises(AssertionError, match="Conventional Commits"):
            dataclasses.replace(
                SPECS["gstreamer-rpath"], commit_subject="Stop shadowing Qt's FFmpeg"
            )

    def test_an_overlong_subject_is_rejected(self):
        with pytest.raises(AssertionError, match="over the"):
            dataclasses.replace(
                SPECS["gstreamer-rpath"], commit_subject="fix(GStreamer): " + "x" * 80
            )

    def test_declaring_neither_subject_nor_groups_is_rejected(self):
        with pytest.raises(AssertionError, match="exactly one"):
            dataclasses.replace(SPECS["gstreamer-rpath"], commit_subject="")

    def test_declaring_both_is_rejected(self):
        with pytest.raises(AssertionError, match="exactly one"):
            dataclasses.replace(SPECS["plugin-sdk"], commit_subject="feat: both")


class TestCommitBody:
    """A single derived commit enters upstream history, so its body must explain the change."""

    def test_every_single_commit_spec_has_a_body_within_72_columns(self):
        for name, spec in SPECS.items():
            if not spec.commit_subject:
                continue
            lines = commit_message(spec).splitlines()
            assert lines[0] == spec.commit_subject and lines[1] == "" and lines[2], name
            assert all(len(line) <= 72 for line in lines), name

    def test_a_subject_without_a_body_is_rejected(self):
        with pytest.raises(AssertionError, match="must set commit_body"):
            dataclasses.replace(SPECS["gstreamer-rpath"], commit_body=())

    def test_a_body_beside_commit_groups_is_rejected(self):
        with pytest.raises(AssertionError, match="must set commit_body"):
            dataclasses.replace(SPECS["plugin-sdk"], commit_body=("Explains nothing.",))

    def test_an_empty_paragraph_is_rejected(self):
        with pytest.raises(AssertionError, match="empty paragraph"):
            dataclasses.replace(SPECS["gstreamer-rpath"], commit_body=("Text.", " "))

    def test_a_forbidden_term_in_the_body_is_rejected(self):
        with pytest.raises(AssertionError, match="must not reach upstream"):
            dataclasses.replace(SPECS["gstreamer-rpath"], commit_body=("Needed by QDrive.",))

    def test_paragraphs_wrap_and_bullets_stay_together(self):
        spec = dataclasses.replace(
            SPECS["gstreamer-rpath"],
            commit_body=(
                "word " * 20,
                "Two fixes:",
                "- First " + "fix " * 20,
                "- Second fix.",
            ),
        )
        assert commit_message(spec) == (
            f"{spec.commit_subject}\n\n"
            + "word " * 13
            + "word\nword word word word word word\n\n"
            + "Two fixes:\n\n"
            + "- First "
            + "fix " * 15
            + "fix\n  fix fix fix fix\n"
            + "- Second fix."
        )


class TestCommitGroups:
    def test_plugin_sdk_partitions_every_declared_path(self):
        spec = SPECS["plugin-sdk"]
        grouped = [p for _subject, paths in spec.commit_groups for p in paths]
        assert sorted(grouped) == sorted(set(spec.include_paths) | set(spec.patch_paths))

    def test_small_specs_stay_single_commit(self):
        """One synthetic commit is right for a 1-3 file spec; groups would be ceremony."""
        for name in ("gstreamer-rpath", "media-backend", "mocklink-bytessent"):
            assert SPECS[name].commit_groups == ()

    def test_omitting_a_path_from_every_group_is_rejected(self):
        spec = SPECS["plugin-sdk"]
        with pytest.raises(AssertionError, match="omit"):
            dataclasses.replace(spec, commit_groups=spec.commit_groups[:-1])

    def test_listing_a_path_twice_is_rejected(self):
        spec = SPECS["plugin-sdk"]
        first_subject, first_paths = spec.commit_groups[0]
        with pytest.raises(AssertionError, match="more than once"):
            dataclasses.replace(
                spec,
                commit_groups=(*spec.commit_groups, (f"{first_subject} (again)", first_paths)),
            )

    def test_grouping_an_undeclared_path_is_rejected(self):
        spec = SPECS["plugin-sdk"]
        with pytest.raises(AssertionError, match="absent from include_paths"):
            dataclasses.replace(
                spec,
                commit_groups=(
                    *spec.commit_groups,
                    ("chore: stray", ("src/Nonexistent/Thing.cc",)),
                ),
            )


class TestCommitInGroups:
    """Exercises the real git behaviour of `_commit_in_groups` in a scratch repo.

    `derive()` cannot be run against this repo while the spec edit is uncommitted (its
    internal checkout refuses to clobber the dirty tooling file), so without this the
    grouped-commit path would ship unexecuted.
    """

    # Subjects here must be Conventional Commits like any real spec's — PRSpec asserts it.
    S = "chore: "

    @staticmethod
    def _git(repo, *args):
        subprocess.run(["git", *args], cwd=repo, check=True, capture_output=True)

    @pytest.fixture
    def repo(self, tmp_path):
        self._git(tmp_path, "init", "-q", "-b", "main")
        self._git(tmp_path, "config", "user.email", "t@example.com")
        self._git(tmp_path, "config", "user.name", "T")
        (tmp_path / "seed.txt").write_text("seed\n")
        self._git(tmp_path, "add", "seed.txt")
        self._git(tmp_path, "commit", "-qm", "seed")
        return tmp_path

    def _spec(self, groups, paths):
        return PRSpec(
            branch="upstream-pr-scratch",
            source_ref="main",
            mainline_ref="mainline",
            include_paths=paths,
            commit_groups=groups,
        )

    def test_each_group_becomes_its_own_commit_in_order(self, repo):
        for name in ("a.txt", "b.txt", "c.txt"):
            (repo / name).write_text(f"{name}\n")
        self._git(repo, "add", "a.txt", "b.txt", "c.txt")

        spec = self._spec(
            ((f"{self.S}first group", ("a.txt", "b.txt")), (f"{self.S}second group", ("c.txt",))),
            ("a.txt", "b.txt", "c.txt"),
        )
        _commit_in_groups(spec, repo)

        log = subprocess.run(
            ["git", "log", "--format=%s"], cwd=repo, capture_output=True, text=True, check=True
        )
        assert log.stdout.split("\n")[:3] == [
            f"{self.S}second group",
            f"{self.S}first group",
            "seed",
        ]

        files = subprocess.run(
            ["git", "show", "--name-only", "--format=", "HEAD~1"],
            cwd=repo,
            capture_output=True,
            text=True,
            check=True,
        )
        assert sorted(files.stdout.split()) == ["a.txt", "b.txt"]

    def test_index_is_empty_afterwards(self, repo):
        (repo / "a.txt").write_text("a\n")
        self._git(repo, "add", "a.txt")
        _commit_in_groups(self._spec(((f"{self.S}only group", ("a.txt",)),), ("a.txt",)), repo)

        staged = subprocess.run(
            ["git", "diff", "--cached", "--name-only"],
            cwd=repo,
            capture_output=True,
            text=True,
            check=True,
        )
        assert not staged.stdout.strip()

    def test_empty_group_is_skipped_not_committed(self, repo):
        """A path whose mainline content already matches the base stages nothing.

        Committing it anyway would put an empty commit in front of a reviewer; `git commit`
        would also fail outright rather than skip, so this is the difference between a
        derivation that completes and one that aborts partway.
        """
        (repo / "a.txt").write_text("a\n")
        self._git(repo, "add", "a.txt")

        spec = self._spec(
            ((f"{self.S}has content", ("a.txt",)), (f"{self.S}nothing staged", ("b.txt",))),
            ("a.txt", "b.txt"),
        )
        _commit_in_groups(spec, repo)

        log = subprocess.run(
            ["git", "log", "--format=%s"], cwd=repo, capture_output=True, text=True, check=True
        )
        assert log.stdout.split("\n")[:2] == [f"{self.S}has content", "seed"]


class TestRegressionInertRelease:
    def test_macos_entitlement_ships_with_the_loader(self):
        """The 2026-08-15 gap: PR 1 carried the plugin loader but not the entitlement.

        Under the hardened runtime dyld refuses to load any library not signed by the app's
        own Team ID, so without this pair the SDK ships and loads nothing on the one
        configuration users install. seam_tokens cannot see it — there is no symbol here.
        """
        spec = SPECS["plugin-sdk"]
        assert _is_covered("deploy/macos/qgroundcontrol-release.entitlements", spec.include_paths)
        assert _is_covered("cmake/install/SignMacBundle.cmake", spec.include_paths)

    def test_settings_page_ships_with_its_registration(self):
        """PluginSettings.qml is unreachable without the JSON entry naming it."""
        spec = SPECS["plugin-sdk"]
        assert _is_covered("src/AppSettings/PluginSettings.qml", spec.include_paths)
        assert _is_covered("src/AppSettings/pages/SettingsPages.json", spec.include_paths)
        assert _is_covered("resources/InstrumentValueIcons/plugins.svg", spec.include_paths)


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-v"]))


class TestCheckWorktree:
    """The worktree mode exists because every other check reads a ref, so a breach is
    invisible until it is committed. These assert it fails on the two things that
    actually reached mainline that way, and passes when neither is present."""

    def test_forbidden_term_in_a_routed_file_fails(self, tmp_path, monkeypatch):
        target = tmp_path / "tools" / "verify_plugin_out_of_tree.py"
        target.parent.mkdir(parents=True)
        target.write_text("# mentions QDrive in a comment\n")

        assert check_worktree(["tools/verify_plugin_out_of_tree.py"], tmp_path) is False

    def test_clean_routed_file_passes(self, tmp_path):
        target = tmp_path / "tools" / "verify_plugin_out_of_tree.py"
        target.parent.mkdir(parents=True)
        target.write_text("# no plugin name here\n")

        assert check_worktree(["tools/verify_plugin_out_of_tree.py"], tmp_path) is True

    def test_unrouted_base_app_path_fails(self, tmp_path):
        target = tmp_path / "src" / "NotRoutedAnywhere.h"
        target.parent.mkdir(parents=True)
        target.write_text("int probe(void);\n")

        assert check_worktree(["src/NotRoutedAnywhere.h"], tmp_path) is False

    def test_plugin_paths_and_exempt_tooling_are_skipped(self, tmp_path):
        for rel in ("plugins/qdrive/src/Thing.cc", "tools/derive_pr_branch.py"):
            f = tmp_path / rel
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_text("qdrive qdrive qdrive\n")

        assert (
            check_worktree(["plugins/qdrive/src/Thing.cc", "tools/derive_pr_branch.py"], tmp_path)
            is True
        )

    def test_a_missing_file_is_not_a_failure(self, tmp_path):
        assert check_worktree(["src/DeletedSinceEdit.h"], tmp_path) is True


class TestSharedPaths:
    """Two sibling specs taking one file whole each get the other's lines in it.

    The 2026-09-30 defect: vehicle-profiles and plugin-sdk both took `src/CMakeLists.txt`,
    so each derived branch would `add_subdirectory` a folder it does not carry, and the
    audit still reported clean. Both specs now strip the other's lines with doc_rewrites.
    """

    @staticmethod
    def _spec(branch, source_ref, paths, rewrites=()):
        return PRSpec(
            branch=branch,
            source_ref=source_ref,
            mainline_ref="mainline",
            include_paths=paths,
            commit_subject="fix: scratch",
            commit_body=("Scratch.",),
            doc_rewrites=rewrites,
        )

    SHARED_FILES = (
        "docs/en/SUMMARY.md",
        "docs/en/qgc-user-guide/settings_view/settings_view.md",
        "src/AppSettings/CMakeLists.txt",
        "src/AppSettings/pages/SettingsPages.json",
        "src/CMakeLists.txt",
        "test/CMakeLists.txt",
        "test/QmlUITests/CMakeLists.txt",
        "test/Utilities/Platform/PlatformTest.cc",
    )

    def test_real_specs_share_exactly_the_split_files(self):
        shared = unstacked_shared_paths(SPECS)
        assert sorted(shared) == list(self.SHARED_FILES)
        # plugin-catalog stacks on plugin-sdk, so it is a sibling of vehicle-profiles too
        # for the two AppSettings files and SUMMARY.md, which it takes whole.
        for path, owners in shared.items():
            expected = ("plugin-sdk", "vehicle-profiles")
            if path.startswith("src/AppSettings/") or path == "docs/en/SUMMARY.md":
                expected = ("plugin-catalog", *expected)
            elif path == "test/QmlUITests/CMakeLists.txt":
                expected = ("plugin-sdk", "ui-test-time-limits")
            elif path == "test/Utilities/Platform/PlatformTest.cc":
                expected = ("media-backend", "test-windows-expectations")
            assert owners == expected, path

    def test_real_specs_pass_with_no_recorded_decision(self):
        """Both specs strip the other's lines, so nothing needs deferring."""
        assert check_shared_paths(SPECS, decided={}) is True

    def test_real_specs_fail_when_one_side_drops_its_rewrites(self):
        stripped = dict(SPECS)
        stripped["vehicle-profiles"] = dataclasses.replace(
            SPECS["vehicle-profiles"], doc_rewrites=()
        )
        assert check_shared_paths(stripped, decided={}) is False

    def test_stacked_specs_may_share_a_file(self):
        """plugin-sdk sits on replay-fidelity; their 16 shared files are sound by design."""
        shared = unstacked_shared_paths(SPECS)
        assert "src/Comms/LogReplayLink.h" not in shared

    def test_siblings_sharing_a_file_fail(self):
        specs = {
            "a": self._spec("upstream-pr-a", "upstream/master", ("src/CMakeLists.txt",)),
            "b": self._spec("upstream-pr-b", "upstream/master", ("src/CMakeLists.txt",)),
        }
        assert unstacked_shared_paths(specs) == {"src/CMakeLists.txt": ("a", "b")}
        assert check_shared_paths(specs, decided={}) is False

    def test_a_directory_and_a_file_under_it_share_the_file(self):
        specs = {
            "a": self._spec("upstream-pr-a", "upstream/master", ("src/Thing",)),
            "b": self._spec("upstream-pr-b", "upstream/master", ("src/Thing/Thing.cc",)),
        }
        assert unstacked_shared_paths(specs) == {"src/Thing/Thing.cc": ("a", "b")}

    def test_a_spec_stacked_on_another_may_share_its_file(self):
        specs = {
            "low": self._spec("upstream-pr-low", "upstream/master", ("src/CMakeLists.txt",)),
            "top": self._spec("upstream-pr-top", "upstream-pr-low", ("src/CMakeLists.txt",)),
        }
        assert unstacked_shared_paths(specs) == {}

    def test_patch_paths_count_as_sharing(self):
        """A sibling's patch is the fork's whole delta on the file, the other spec's included."""
        specs = {
            "a": self._spec("upstream-pr-a", "upstream/master", ("src/Other.cc",)),
            "b": self._spec("upstream-pr-b", "upstream/master", ("src/Else.cc",)),
        }
        specs["a"] = dataclasses.replace(specs["a"], patch_paths=("src/CMakeLists.txt",))
        specs["b"] = dataclasses.replace(specs["b"], patch_paths=("src/CMakeLists.txt",))
        assert unstacked_shared_paths(specs) == {"src/CMakeLists.txt": ("a", "b")}

    def test_stacking_through_a_middle_spec_counts(self):
        specs = {
            "low": self._spec("upstream-pr-low", "upstream/master", ("src/CMakeLists.txt",)),
            "mid": self._spec("upstream-pr-mid", "upstream-pr-low", ("src/Other.cc",)),
            "top": self._spec("upstream-pr-top", "upstream-pr-mid", ("src/CMakeLists.txt",)),
        }
        assert unstacked_shared_paths(specs) == {}

    PATH = "src/CMakeLists.txt"
    DROP_B = ((PATH, (("add_subdirectory(B)\n", ""),)),)
    DROP_A = ((PATH, (("add_subdirectory(A)\n", ""),)),)

    def test_rewrites_in_every_sharing_spec_count_as_the_split(self):
        specs = {
            "a": self._spec("upstream-pr-a", "upstream/master", (self.PATH,), self.DROP_B),
            "b": self._spec("upstream-pr-b", "upstream/master", (self.PATH,), self.DROP_A),
        }
        assert rewrites_for(specs["a"], self.PATH) == (("add_subdirectory(B)\n", ""),)
        assert check_shared_paths(specs, decided={}) is True

    def test_a_rewrite_in_only_one_spec_still_fails(self):
        specs = {
            "a": self._spec("upstream-pr-a", "upstream/master", (self.PATH,), self.DROP_B),
            "b": self._spec("upstream-pr-b", "upstream/master", (self.PATH,)),
        }
        assert check_shared_paths(specs, decided={}) is False

    def test_every_decision_records_a_reason(self):
        for path, reason in _SHARED_BY_DECISION.items():
            assert reason.strip(), f"{path} is deferred with no recorded reason"

    def test_no_decision_outlives_its_split(self):
        """Once every sharing spec has its rewrites, the deferral is stale — delete it."""
        shared = unstacked_shared_paths(SPECS)
        for path in _SHARED_BY_DECISION:
            assert path in shared, f"{path} is no longer shared; remove it from _SHARED_BY_DECISION"
            assert not all(rewrites_for(SPECS[name], path) for name in shared[path]), (
                f"{path} is split by doc_rewrites; remove it from _SHARED_BY_DECISION"
            )


class TestDeriveFromAnotherBranch:
    """`--mainline` derives from a fix branch that has not landed on the mainline yet."""

    @pytest.fixture
    def repo(self, tmp_path, monkeypatch):
        def git(*args):
            done = subprocess.run(
                ["git", "-C", str(tmp_path), *args], check=True, capture_output=True, text=True
            )
            return done.stdout.strip()

        git("init", "-q", "-b", "base")
        git("config", "user.email", "test@example.com")
        git("config", "user.name", "Test")
        for branch, text in (("base", "base"), ("main-line", "old"), ("auto/fix", "fixed")):
            if branch != "base":
                git("checkout", "-q", "-b", branch)
            (tmp_path / "a.txt").write_text(text, encoding="utf-8")
            git("add", "a.txt")
            git("commit", "-q", "-m", text)
        spec = PRSpec(
            branch="pr-demo",
            source_ref="base",
            mainline_ref="main-line",
            upstream_ref="base",
            include_paths=("a.txt",),
            commit_subject="fix(Demo): change a",
            commit_body=("It changes a.",),
        )
        monkeypatch.setattr(derive_pr_branch, "SPECS", {"demo": spec})
        monkeypatch.setattr(derive_pr_branch, "find_repo_root", lambda _start: tmp_path)
        return git

    def _main(self, monkeypatch, *args):
        monkeypatch.setattr("sys.argv", ["derive_pr_branch.py", "demo", *args])
        return derive_pr_branch.main()

    def test_content_comes_from_the_named_branch(self, repo, monkeypatch):
        assert self._main(monkeypatch, "--mainline", "auto/fix") == 0
        assert repo("show", "pr-demo:a.txt") == "fixed"
        assert repo("branch", "--show-current") == "auto/fix"

    def test_default_is_the_spec_mainline(self, repo, monkeypatch):
        assert self._main(monkeypatch) == 0
        assert repo("show", "pr-demo:a.txt") == "old"

    def test_unknown_branch_moves_nothing(self, repo, monkeypatch):
        with pytest.raises(SystemExit):
            self._main(monkeypatch, "--mainline", "auto/typo")
        assert repo("branch", "--list", "pr-demo") == ""
