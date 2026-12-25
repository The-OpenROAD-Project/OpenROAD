# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

"""Check the permissions of jobs that call a reusable workflow of this repository.

A called workflow cannot get more permissions than the job that calls it.
If one of its jobs asks for more, GitHub rejects the whole run of the caller
before any job starts, also when an `if` would skip that job. A scheduled
caller can hide this for months.
"""

import pathlib
import unittest

import yaml

WORKFLOWS = pathlib.Path(".github/workflows")
LOCAL_PREFIX = "./.github/workflows/"
LEVELS = {"none": 0, "read": 1, "write": 2, "read-all": 1, "write-all": 2}


def level(permissions, scope):
    """Return the access level that a `permissions` value gives for a scope."""
    if isinstance(permissions, str):
        return LEVELS[permissions]
    return LEVELS[(permissions or {}).get(scope, "none")]


def excess_permissions(granted, requested):
    """List the scopes in `requested` that `granted` does not cover."""
    if isinstance(requested, str):
        covered = isinstance(granted, str) and LEVELS[granted] >= LEVELS[requested]
        return [] if covered else [requested]
    return [
        f"{scope}: {access}"
        for scope, access in (requested or {}).items()
        if level(granted, scope) < LEVELS[access]
    ]


def check_call(caller, job_name, called):
    """Return one problem for each called job that asks for too much."""
    job = caller["jobs"][job_name]
    if "permissions" not in job and "permissions" not in caller:
        return [f"{job_name} calls a workflow and must set its permissions"]
    granted = job.get("permissions", caller.get("permissions"))
    problems = []
    for called_name, called_job in called["jobs"].items():
        # Without a value, the called job gets what the caller grants.
        requested = called_job.get("permissions", called.get("permissions", {}))
        excess = excess_permissions(granted, requested)
        if excess:
            problems.append(
                f"{job_name} does not grant {', '.join(excess)} to {called_name}"
            )
    return problems


class WorkflowPermissionsTest(unittest.TestCase):
    def test_check_finds_a_missing_permission(self):
        called = {
            "permissions": {"contents": "read"},
            "jobs": {
                "build": {},
                "publish": {"permissions": {"contents": "write", "id-token": "write"}},
            },
        }
        caller = {"jobs": {"release": {"permissions": {"contents": "write"}}}}
        self.assertEqual(
            check_call(caller, "release", called),
            ["release does not grant id-token: write to publish"],
        )
        caller["jobs"]["release"]["permissions"]["id-token"] = "write"
        self.assertEqual(check_call(caller, "release", called), [])

    def test_callers_grant_what_called_workflows_request(self):
        workflows = {
            path.name: yaml.safe_load(path.read_text())
            for path in WORKFLOWS.glob("*.yml")
        }
        calls = [
            (name, job_name, job["uses"].removeprefix(LOCAL_PREFIX))
            for name, workflow in workflows.items()
            for job_name, job in workflow["jobs"].items()
            if job.get("uses", "").startswith(LOCAL_PREFIX)
        ]
        self.assertIn(
            (
                "github-actions-quarterly-tag.yml",
                "release-packages",
                "github-actions-release-packages.yml",
            ),
            calls,
        )
        for name, job_name, called_name in calls:
            with self.subTest(caller=name, job=job_name):
                problems = check_call(workflows[name], job_name, workflows[called_name])
                self.assertEqual(problems, [])

    def test_attest_jobs_request_required_permissions(self):
        workflows = {
            path.name: yaml.safe_load(path.read_text())
            for path in WORKFLOWS.glob("*.yml")
        }
        attest_jobs = [
            (name, job_name, workflow, job)
            for name, workflow in workflows.items()
            for job_name, job in workflow["jobs"].items()
            if any(
                step.get("uses", "").startswith("actions/attest@")
                for step in job.get("steps", [])
            )
        ]
        self.assertIn(
            ("github-actions-release-packages.yml", "publish"),
            [(name, job_name) for name, job_name, _, _ in attest_jobs],
        )
        for name, job_name, workflow, job in attest_jobs:
            with self.subTest(workflow=name, job=job_name):
                granted = job.get("permissions", workflow.get("permissions"))
                excess = excess_permissions(
                    granted,
                    {"id-token": "write", "attestations": "write", "contents": "read"},
                )
                self.assertEqual(excess, [])


if __name__ == "__main__":
    unittest.main()
