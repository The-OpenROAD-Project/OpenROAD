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
    # pnpm 12 prepends a separate YAML document for packageManagerDependencies
    # before the project lockfile document.
    with open(path, encoding="utf-8") as f:
        docs = [doc for doc in yaml.safe_load_all(f) if doc]
    return docs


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
            lock = docs[-1]
            pm_doc = docs[0] if len(docs) > 1 else None
            self.projects[project_dir] = (manifest, workspace, lock, pm_doc)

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
        for project_dir, manager in managers.items():
            with self.subTest(project=project_dir):
                self.assertTrue(
                    manager and manager.startswith("pnpm@"),
                    f"pin packageManager in {project_dir}/package.json",
                )
        self.assertEqual(
            len(set(managers.values())),
            1,
            f"keep packageManager identical across web packages: {managers}",
        )
        for project_dir, (manifest, _, _, pm_doc) in self.projects.items():
            if pm_doc is None:
                continue
            with self.subTest(project=project_dir):
                want_ver = manifest["packageManager"].split("@", 1)[1].split("+", 1)[0]
                pm_deps = (
                    pm_doc.get("importers", {})
                    .get(".", {})
                    .get("packageManagerDependencies", {})
                )
                locked_ver = (pm_deps.get("pnpm") or {}).get("version")
                self.assertEqual(
                    locked_ver,
                    want_ver,
                    f"regenerate the lock: {_fix_cmd(project_dir)}",
                )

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
