# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
#
# rules_js installs what pnpm-lock.yaml says and reads only workspace settings
# from pnpm-workspace.yaml, so drift between package.json, pnpm-workspace.yaml,
# and pnpm-lock.yaml would go unnoticed.

import json
import os
import unittest

import yaml

_PROJECTS = (
    "openroad/web",
    "openroad/web/test",
)


def _fix_cmd(project_dir):
    return (
        f"bazelisk run -- @pnpm//:pnpm --dir $PWD/{project_dir} install --lockfile-only"
    )


def _load_pnpm_lock(path):
    # Preserve raw documents (including None for a trailing '---') so an empty
    # trailing document fails here rather than silently yielding an empty lock
    # in rules_js's yq parser.
    with open(path, encoding="utf-8") as f:
        return list(yaml.safe_load_all(f))


def _split_pkg_spec(spec):
    # Split "pkg@ver" or "@scope/pkg@ver" into (name, version_prefix).
    idx = spec.rfind("@")
    if idx <= 0:
        return spec, ""
    return spec[:idx], spec[idx + 1 :]


def _snapshot_matches(snapshot_key, pkg_name, ver_spec):
    # Snapshot keys look like "eslint@10.16.0" or "eslint@10.16.0(jiti@2.6.1)".
    base_key = snapshot_key.split("(", 1)[0]
    snap_name, snap_ver = _split_pkg_spec(base_key)
    if snap_name != pkg_name:
        return False
    if not ver_spec:
        return True
    return snap_ver == ver_spec or snap_ver.startswith(f"{ver_spec}.")


def _check_package_manager_lock(case, project_dir, manifest, docs):
    fix = _fix_cmd(project_dir)
    manager = manifest.get("packageManager") or ""
    case.assertTrue(
        manager.startswith("pnpm@"),
        f"pin packageManager in {project_dir}/package.json",
    )
    want_ver = manager.split("@", 1)[1].split("+", 1)[0]
    major_str = want_ver.split(".", 1)[0]
    case.assertTrue(
        major_str.isdigit(),
        f"invalid packageManager version {manager!r} in {project_dir}/package.json",
    )
    major = int(major_str)

    case.assertTrue(docs, f"empty lockfile in {project_dir}: {fix}")
    project_doc = docs[-1]
    case.assertIsInstance(
        project_doc,
        dict,
        f"final YAML document in {project_dir}/pnpm-lock.yaml must be a mapping: {fix}",
    )
    case.assertIn(
        "lockfileVersion",
        project_doc,
        f"missing lockfileVersion in {project_dir}/pnpm-lock.yaml: {fix}",
    )

    if major >= 12:
        case.assertEqual(
            len(docs),
            2,
            f"expected 2 YAML documents in pnpm {major} lockfile for {project_dir}: {fix}",
        )
        pm_doc = docs[0]
        case.assertIsInstance(
            pm_doc,
            dict,
            f"leading packageManager document in {project_dir}/pnpm-lock.yaml must be a mapping: {fix}",
        )
        importers = pm_doc.get("importers") or {}
        root_importer = importers.get(".") or {}
        pm_deps = root_importer.get("packageManagerDependencies") or {}
        pnpm_entry = pm_deps.get("pnpm") or {}
        case.assertEqual(
            pnpm_entry.get("version"),
            want_ver,
            f"locked packageManagerDependencies.pnpm.version drift in {project_dir}: {fix}",
        )
        case.assertEqual(
            pnpm_entry.get("specifier"),
            want_ver,
            f"locked packageManagerDependencies.pnpm.specifier drift in {project_dir}: {fix}",
        )
    else:
        case.assertEqual(
            len(docs),
            1,
            f"expected 1 YAML document in pnpm {major} lockfile for {project_dir}: {fix}",
        )


def _check_package_extensions(case, project_dir, workspace, lock):
    fix = _fix_cmd(project_dir)
    extensions = workspace.get("packageExtensions") or {}
    checksum = lock.get("packageExtensionsChecksum")
    case.assertEqual(
        bool(checksum),
        bool(extensions),
        f"packageExtensionsChecksum drift in {project_dir}: {fix}",
    )
    snapshots = lock.get("snapshots") or {}
    for pkg_spec, ext in extensions.items():
        pkg_name, ver_spec = _split_pkg_spec(pkg_spec)
        matching = [
            (key, snap or {})
            for key, snap in snapshots.items()
            if _snapshot_matches(key, pkg_name, ver_spec)
        ]
        case.assertTrue(
            matching,
            f"no locked snapshot matches packageExtensions entry {pkg_spec!r}: {fix}",
        )
        for section in ("dependencies", "optionalDependencies"):
            for dep_name, dep_ver in (ext.get(section) or {}).items():
                for snap_key, snap in matching:
                    locked_deps = snap.get(section) or {}
                    case.assertIn(
                        dep_name,
                        locked_deps,
                        f"{snap_key} is missing {section}.{dep_name} from "
                        f"packageExtensions: {fix}",
                    )
                    actual = str(locked_deps[dep_name]).split("(", 1)[0]
                    case.assertEqual(
                        actual,
                        str(dep_ver),
                        f"{snap_key} {section}.{dep_name} version mismatch "
                        f"with packageExtensions: {fix}",
                    )


class LockMatchesManifest(unittest.TestCase):
    def setUp(self):
        self.projects = {}
        for project_dir in _PROJECTS:
            with open(os.path.join(project_dir, "package.json"), encoding="utf-8") as f:
                manifest = json.load(f)
            with open(
                os.path.join(project_dir, "pnpm-workspace.yaml"), encoding="utf-8"
            ) as f:
                workspace = yaml.safe_load(f) or {}
            docs = _load_pnpm_lock(os.path.join(project_dir, "pnpm-lock.yaml"))
            lock = docs[-1] if docs and isinstance(docs[-1], dict) else {}
            self.projects[project_dir] = (manifest, workspace, lock, docs)

    def test_no_pnpm_section_in_package_json(self):
        for project_dir, (manifest, _, _, _) in self.projects.items():
            with self.subTest(project=project_dir):
                self.assertNotIn(
                    "pnpm",
                    manifest,
                    f"keep pnpm settings in {project_dir}/pnpm-workspace.yaml "
                    "so pnpm 10+ and Dependabot read them",
                )

    def test_package_manager_consistent(self):
        managers = {
            project_dir: manifest.get("packageManager")
            for project_dir, (manifest, _, _, _) in self.projects.items()
        }
        self.assertEqual(
            len(set(managers.values())),
            1,
            f"keep packageManager identical across web packages: {managers}",
        )
        for project_dir, (manifest, _, _, docs) in self.projects.items():
            with self.subTest(project=project_dir):
                _check_package_manager_lock(self, project_dir, manifest, docs)

    def test_specifiers(self):
        for project_dir, (manifest, _, lock, _) in self.projects.items():
            with self.subTest(project=project_dir):
                wanted = {
                    **manifest.get("dependencies", {}),
                    **manifest.get("devDependencies", {}),
                }
                importer = lock["importers"]["."]
                locked = {
                    name: entry["specifier"]
                    for section in ("dependencies", "devDependencies")
                    for name, entry in (importer.get(section) or {}).items()
                }
                self.assertEqual(
                    locked, wanted, f"regenerate the lock: {_fix_cmd(project_dir)}"
                )

    def test_overrides(self):
        for project_dir, (_, workspace, lock, _) in self.projects.items():
            with self.subTest(project=project_dir):
                wanted = workspace.get("overrides") or {}
                locked = lock.get("overrides") or {}
                self.assertEqual(
                    locked, wanted, f"regenerate the lock: {_fix_cmd(project_dir)}"
                )

    def test_package_extensions(self):
        for project_dir, (_, workspace, lock, _) in self.projects.items():
            with self.subTest(project=project_dir):
                _check_package_extensions(self, project_dir, workspace, lock)


class PackageManagerLockValidationTest(unittest.TestCase):
    def _sample(self):
        manifest = {"packageManager": "pnpm@12.8.2"}
        pm_doc = {
            "lockfileVersion": "9.0",
            "importers": {
                ".": {
                    "packageManagerDependencies": {
                        "pnpm": {"specifier": "12.8.2", "version": "12.8.2"}
                    }
                }
            },
        }
        project_doc = {"lockfileVersion": "9.0", "importers": {".": {}}}
        return manifest, [pm_doc, project_doc]

    def test_accepts_valid_pnpm12_lock_with_or_without_hash(self):
        manifest, docs = self._sample()
        _check_package_manager_lock(self, "openroad/web", manifest, docs)
        manifest["packageManager"] = "pnpm@12.8.2+sha512.deadbeef"
        _check_package_manager_lock(self, "openroad/web", manifest, docs)

    def test_rejects_missing_package_manager_doc_on_pnpm12(self):
        manifest, docs = self._sample()
        with self.assertRaises(AssertionError):
            _check_package_manager_lock(self, "openroad/web", manifest, [docs[1]])

    def test_rejects_version_mismatch(self):
        manifest, docs = self._sample()
        docs[0]["importers"]["."]["packageManagerDependencies"]["pnpm"][
            "version"
        ] = "12.8.1"
        with self.assertRaises(AssertionError):
            _check_package_manager_lock(self, "openroad/web", manifest, docs)

    def test_rejects_trailing_empty_document(self):
        manifest, docs = self._sample()
        with self.assertRaises(AssertionError):
            _check_package_manager_lock(self, "openroad/web", manifest, [*docs, None])

    def test_rejects_null_importers_mapping(self):
        manifest, docs = self._sample()
        docs[0]["importers"] = None
        with self.assertRaises(AssertionError):
            _check_package_manager_lock(self, "openroad/web", manifest, docs)


class PackageExtensionsValidationTest(unittest.TestCase):
    def _sample(self):
        workspace = {
            "packageExtensions": {"eslint@10": {"dependencies": {"chalk": "4.1.2"}}}
        }
        lock = {
            "packageExtensionsChecksum": "sha256-abc",
            "snapshots": {
                "eslint@10.16.0(jiti@2.6.1)": {"dependencies": {"chalk": "4.1.2"}}
            },
        }
        return workspace, lock

    def test_rejects_stale_checksum_when_extensions_removed(self):
        _, lock = self._sample()
        with self.assertRaises(AssertionError):
            _check_package_extensions(self, "openroad/web", {}, lock)

    def test_rejects_missing_checksum_when_extensions_declared(self):
        workspace, lock = self._sample()
        del lock["packageExtensionsChecksum"]
        with self.assertRaises(AssertionError):
            _check_package_extensions(self, "openroad/web", workspace, lock)

    def test_rejects_version_mismatch_in_snapshot(self):
        workspace, lock = self._sample()
        workspace["packageExtensions"]["eslint@10"]["dependencies"]["chalk"] = "4.1.1"
        with self.assertRaises(AssertionError):
            _check_package_extensions(self, "openroad/web", workspace, lock)

    def test_rejects_missing_dependency_in_snapshot(self):
        workspace, lock = self._sample()
        lock["snapshots"]["eslint@10.16.0(jiti@2.6.1)"]["dependencies"].clear()
        with self.assertRaises(AssertionError):
            _check_package_extensions(self, "openroad/web", workspace, lock)


if __name__ == "__main__":
    unittest.main()
