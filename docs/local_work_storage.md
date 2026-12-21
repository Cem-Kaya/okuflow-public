# Local development storage

New project-local build, test, scratch and CAB-cache data goes under
`<repo>\.work` by default. Set `OKUFLOW_WORK_DIR` to an absolute private
directory to relocate these outputs. For a separate release tree use
`OKUFLOW_AGENT_RELEASE_BUILD_DIR`. See the [developer guide](developer_guide.md)
for supported overrides. Keep physical drive names, usernames, checkout paths
and migration receipts out of published documentation and release metadata.

Caches, fixtures, test evidence and release scratch that scripts create go under
the primary checkout's ignored `.build` folder (`Get-OkuFlowLocalPath` in
`scripts/windows-build/work_dir.ps1`); linked worktrees share it. Release
artifacts go to `.release\<version>`. Scripts create nothing on other drives or
at a drive root. Secrets (Android signing, Google Play credentials) and the
installed app's own data (`OkuFlow`, `mcp-instances`, model and engine caches)
stay in `%LOCALAPPDATA%\OkuFlow`.

## Existing work folders

Historical evidence references use `<private-work-root>` for the workstation's
original `local-work-data` directory. The relative paths identify the same
evidence if that directory has moved.

Older workstations can have a separate storage root with the following folders.

| Folder | Contents |
| --- | --- |
| `local-work-data` | Build outputs, development SDKs, OCR models and engines, installer artifacts, test evidence and older worktrees |
| `t3-worktrees` | Relocated checkouts and redirected build outputs |
| Migration archive | Original inventory, copy failures, SHA-256 and structure manifests, Git state, cleanup receipts and a retired snapshot |

Individual T3 worktrees may be NTFS junctions.
They preserve Git registrations, thread bindings and absolute CMake and SDK
paths. Disk analyzers that follow them may show the same files twice. Inspect
existing directories before configuring new checkouts. Preserve junctions and
never replace a populated build directory without verified relocation. Do not
move active source directories while applications hold them open. A redirected
build folder does not imply an additional live checkout.

Leave private signing, Google Play, app state, MCP instances, system tools and
credentials in place. Verify file contents, junction targets, worktree HEADs
and uncommitted changes before removing a source copy. Retain the private
migration archive and keep the retired snapshot's Git pointer disabled.
Storage verification does not clear failed or unfinished test evidence.

The synthetic bundle-publication fixture resolves its own scratch-root junction
to its physical destination before creating cases. Publication rejects reparse
paths at every ancestor and inside a bundle. The dedicated reparse-refusal
scenario still applies.
