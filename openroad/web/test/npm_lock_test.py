# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
#
# rules_js installs what openroad/web/pnpm-lock.yaml says and never reads
# package.json or pnpm-workspace.yaml, so drift between manifests and the lock
# would go unnoticed.

import json
import unittest

import yaml

_FIX = "bazelisk run -- @pnpm//:pnpm --dir $PWD/openroad/web install --lockfile-only"


class LockMatchesManifest(unittest.TestCase):
    def setUp(self):
        with open("openroad/web/package.json", encoding="utf-8") as f:
            self.manifest = json.load(f)
        with open("openroad/web/pnpm-workspace.yaml", encoding="utf-8") as f:
            self.workspace = yaml.safe_load(f) or {}
        with open("openroad/web/pnpm-lock.yaml", encoding="utf-8") as f:
            self.lock = yaml.safe_load(f)

    def test_specifiers(self):
        wanted = {
            **self.manifest.get("dependencies", {}),
            **self.manifest.get("devDependencies", {}),
        }
        importer = self.lock["importers"]["."]
        locked = {
            name: entry["specifier"]
            for section in ("dependencies", "devDependencies")
            for name, entry in (importer.get(section) or {}).items()
        }
        self.assertEqual(locked, wanted, f"regenerate the lock: {_FIX}")

    def test_overrides(self):
        self.assertNotIn(
            "pnpm",
            self.manifest,
            "keep pnpm settings in openroad/web/pnpm-workspace.yaml so pnpm 10+ and Dependabot read them",
        )
        wanted = self.workspace.get("overrides") or {}
        locked = self.lock.get("overrides") or {}
        self.assertEqual(locked, wanted, f"regenerate the lock: {_FIX}")

    def test_package_extensions(self):
        if self.workspace.get("packageExtensions"):
            self.assertTrue(
                self.lock.get("packageExtensionsChecksum"),
                f"regenerate the lock so packageExtensions are applied: {_FIX}",
            )


if __name__ == "__main__":
    unittest.main()
