# Codex OpenROAD Workflow

This file records the workflow rule for Codex work on this OpenROAD project.

## Source Of Truth

Use the GitHub branch as the primary workspace. Filler repair development
continues on [`claude/wizardly-carson-secahu`](https://github.com/RamboJHB/OpenROAD/tree/claude/wizardly-carson-secahu).
The [original planning branch](https://github.com/RamboJHB/OpenROAD/tree/claude/filler-vt-overlay-repair-plan-2023)
predates the current implementation.

For placement behavior and the engine-local name guarantee, see the
[filler repair specification](filler_vt_overlay_repair_spec.md). For the
migration file list, build instructions and checked revision, see the
[handoff](../src/dpl2/HandOff.md).

## Required Workflow

1. Read, inspect, edit, and validate files on the GitHub branch first.
2. Do not treat the local `C:\Users\hbjiang\Documents\OpenRoad` directory as the source of truth.
3. Do not default to editing local files and then pushing from local.
4. After GitHub work is complete, sync or copy the final GitHub state back to local as a backup only.
5. If GitHub connector access is unavailable or unstable, report that clearly and provide a GitHub web-editable patch or exact file content for manual update.

## Local Directory Role

The local directory is only a backup/mirror for convenience. It may be used for reading, temporary comparison, or backup after the GitHub branch has been updated, but it must not lead the workflow.
