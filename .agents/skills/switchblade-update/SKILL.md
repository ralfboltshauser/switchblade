---
name: switchblade-update
description: Update Switchblade, sync the personal fork with anomalyco/dev, build, publish, install and verify the local Mac app.
---

# Update Switchblade

For an update request, work in the main checkout on personal. The request authorizes
the full release to origin/personal and replacement of the installed app. Never
push upstream, dev or production. Preserve unrelated changes. Inspect git status,
remotes and any pending merge first. If personal has unpublished commits, check
that they are intended for release before publishing.

Run ./scripts/release-personal.sh directly. Do not invoke scripts/update-switchblade
from this thread because it starts another thread. The release script fetches,
merges, builds and signs the staged tree, commits a successful merge, pushes,
backs up the app, restarts it and verifies the running local build.

On ANY conflict, stop before editing, staging or selecting a side. Read the
conflicting hunks, explain both behaviors and recommend a resolution for each.
Ask Ralf in this T3 thread and wait for his answer. Leave the merge in place.
After approval resolve only the agreed files, stage them explicitly, review
git diff --cached and run ./scripts/release-personal.sh --continue.
The target SHA lives in .git/switchblade-update.target. After an explicitly
requested git merge --abort, remove only that marker. Never discard local work.
If the build failed during a merge, fix the cause and resume with --continue.
After publication, retry installation alone with ./scripts/install-personal.sh
"$(git rev-parse HEAD^{tree})" on one line after confirming the published SHA.

Verify origin/personal equals HEAD and the latest upstream/dev is an ancestor.
Report both revisions, running status and any failures or rollback. A local
version string alone cannot identify the build.
