#!/usr/bin/env python3
"""Verify GitHub Actions workflow/action YAML syntax and structure.

The checker is intentionally dependency-light (PyYAML only) and validates
what GitHub actually needs from these files:

  * the document parses as a mapping;
  * a workflow has a name, at least one job, every job has `runs-on`
    and a non-empty `steps` list, every step has either `uses` or `run`;
  * the trigger block is present and contains known trigger names;
  * when a `permissions:` block exists it is a mapping of scope->level.

FIXED (v4.6.0): RPT-§16.2 — PyYAML implements YAML 1.1, where the
unquoted key `on:` is a boolean (`True`), so the old code read
`result.get("on")` as an empty dict and always printed `Triggers: []`.
The trigger block is now looked up through a helper that accepts the
boolean, string and True-key spellings; the file list is derived from
the directory instead of hardcoding one workflow plus the (removed)
orphan composite action.
"""

import os
import sys

import yaml


VALID_TRIGGERS = {
    "push", "pull_request", "pull_request_target", "workflow_dispatch",
    "workflow_call", "workflow_run", "schedule", "release", "issues",
    "issue_comment", "label", "create", "delete", "fork", "gollum",
    "page_build", "public", "repository_dispatch", "status", "watch",
    "discussion", "discussion_comment", "merge_group",
}


def load_yaml(path):
    with open(path, encoding="utf-8") as f:
        return yaml.safe_load(f)


def get_triggers(doc):
    """Return the trigger mapping regardless of YAML 1.1 `on` parsing.

    PyYAML resolves the plain scalar ``on`` to the boolean ``True`` in
    the *key* position, so the parsed dict may contain ``True`` instead
    of ``"on"``.  Accept all spellings; return {} when absent.
    """
    for key in ("on", True, "true", "True"):
        if key in doc:
            return doc[key]
    return {}


def validate_workflow(path, doc, errors):
    rel = os.path.relpath(path)
    if not isinstance(doc, dict):
        errors.append(f"{rel}: document is not a mapping")
        return
    if not doc.get("name"):
        errors.append(f"{rel}: missing workflow name")

    triggers = get_triggers(doc)
    names = set()
    if isinstance(triggers, str):
        names.add(triggers)
    elif isinstance(triggers, list):
        names.update(str(t) for t in triggers)
    elif isinstance(triggers, dict):
        names.update(str(t) for t in triggers)
    elif triggers:
        errors.append(f"{rel}: trigger block is neither string/list/mapping")
    unknown = names - VALID_TRIGGERS
    if unknown:
        errors.append(f"{rel}: unknown trigger(s): {sorted(unknown)}")
    if not names:
        errors.append(f"{rel}: no trigger declared")

    perms = doc.get("permissions")
    if perms is not None and not isinstance(perms, (dict, str)):
        errors.append(f"{rel}: permissions must be a mapping or 'read-all'/'write-all'")

    jobs = doc.get("jobs")
    if not isinstance(jobs, dict) or not jobs:
        errors.append(f"{rel}: no jobs defined")
        return
    for job_name, job in jobs.items():
        if not isinstance(job, dict):
            errors.append(f"{rel}: job '{job_name}' is not a mapping")
            continue
        if "uses" in job:
            continue  # reusable-workflow job: no runs-on/steps required
        if "runs-on" not in job:
            errors.append(f"{rel}: job '{job_name}' has no runs-on")
        steps = job.get("steps")
        if not isinstance(steps, list) or not steps:
            errors.append(f"{rel}: job '{job_name}' has no steps")
            continue
        for idx, step in enumerate(steps, 1):
            if not isinstance(step, dict):
                errors.append(f"{rel}: job '{job_name}' step {idx} is not a mapping")
                continue
            if "uses" not in step and "run" not in step:
                errors.append(
                    f"{rel}: job '{job_name}' step {idx} has neither uses nor run")
    print(f"[OK] {rel}")
    print(f"     Name: {doc.get('name', 'N/A')}")
    print(f"     Jobs: {sorted(jobs)}")
    print(f"     Triggers: {sorted(names)}")
    print(f"     Permissions: {perms if perms is not None else '(inherited default)'}")

    # Informational (not a failure): list `uses:` references that are not
    # immutable 40-hex commit pins.  Local actions (`./...`) are exempt.
    # See .review/FIX-build-docs.md for the remaining pin that needs the
    # upstream commit SHA (no network in the repair environment).
    unpinned = []
    for job in jobs.values():
        if not isinstance(job, dict):
            continue
        for step in job.get("steps", []) or []:
            uses = step.get("uses") if isinstance(step, dict) else None
            if not uses or uses.startswith("./"):
                continue
            ref = uses.rsplit("@", 1)[-1] if "@" in uses else ""
            if not (len(ref) == 40 and all(c in "0123456789abcdef" for c in ref.lower())):
                unpinned.append(uses)
    if unpinned:
        print(f"     NOTE unpinned action(s): {sorted(set(unpinned))}")


def validate_action(path, doc, errors):
    rel = os.path.relpath(path)
    if not isinstance(doc, dict):
        errors.append(f"{rel}: document is not a mapping")
        return
    if not doc.get("name"):
        errors.append(f"{rel}: missing action name")
    runs = doc.get("runs")
    if not isinstance(runs, dict):
        errors.append(f"{rel}: missing runs block")
        return
    if runs.get("using") not in ("composite", "node20", "node16", "docker"):
        errors.append(f"{rel}: unsupported runs.using={runs.get('using')!r}")
    print(f"[OK] {rel}")
    print(f"     Name: {doc.get('name', 'N/A')}")
    print(f"     Kind: {runs.get('using')}")


def main():
    base = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    errors = []
    checked = 0

    workflows_dir = os.path.join(base, ".github", "workflows")
    for name in sorted(os.listdir(workflows_dir)):
        if not name.endswith((".yml", ".yaml")):
            continue
        path = os.path.join(workflows_dir, name)
        try:
            doc = load_yaml(path)
        except Exception as exc:  # noqa: BLE001 - report any parser error
            errors.append(f"{os.path.relpath(path)}: {exc}")
            continue
        validate_workflow(path, doc, errors)
        checked += 1

    actions_dir = os.path.join(base, ".github", "actions")
    if os.path.isdir(actions_dir):
        for name in sorted(os.listdir(actions_dir)):
            action = os.path.join(actions_dir, name, "action.yml")
            if not os.path.isfile(action):
                continue
            try:
                doc = load_yaml(action)
            except Exception as exc:  # noqa: BLE001
                errors.append(f"{os.path.relpath(action)}: {exc}")
                continue
            validate_action(action, doc, errors)
            checked += 1

    if errors:
        print()
        for err in errors:
            print(f"[FAIL] {err}")
        print(f"\n{len(errors)} problem(s) in {checked} file(s).")
        return 1
    print(f"\nAll {checked} workflow/action file(s) validated successfully.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
