#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Publishes the private repository's tree as one new commit on the public
# repository, without sending any of the private history:
#
#   PUBLIC_URL=<git url of the public repository> ./scripts/sync/export_to_public.sh [rev]
#
# The commit is built from the tree of `rev` (default HEAD) minus the paths in
# scripts/sync/exclude.txt, on top of the public branch's tip, and pushed to it.
# Submodule pointers come along as they are. Its message ends in
# `Synced-From: <private sha>`, which import_from_public.sh reads back.
#
# It does nothing when the public tree already equals the new one. It refuses
# when the public tip holds a change not yet imported into this repository
# (the commit would undo it); import_from_public.sh brings it in first.
#
#   PUBLIC_BRANCH       branch of the public repository (default main)
#   SYNC_AUTHOR_NAME,   who the commit is by (default: nemoOS sync,
#   SYNC_AUTHOR_EMAIL   noreply@github.com)
#   SYNC_DRY_RUN=1      build the commit and print it, do not push
#
#===----------------------------------------------------------------------===#
set -euo pipefail
: "${PUBLIC_URL:?PUBLIC_URL is the git url of the public repository}"
BRANCH="${PUBLIC_BRANCH:-main}"
ROOT="$(git rev-parse --show-toplevel)"
cd "$ROOT"
SRC="$(git rev-parse --verify "${1:-HEAD}^{commit}")"
SYNC_REF="refs/sync/public"

public_tip() {
    git fetch --quiet --no-tags "$PUBLIC_URL" "+refs/heads/$BRANCH:$SYNC_REF" 2>/dev/null &&
        git rev-parse --verify "$SYNC_REF^{commit}"
}

# The tree of $SRC without the excluded paths, written through a scratch index
# so the working tree and the real index stay as they are.
published_tree() {
    local index pattern tree
    index="$(mktemp -u)"
    GIT_INDEX_FILE="$index" git read-tree "$SRC"
    while read -r pattern; do
        GIT_INDEX_FILE="$index" git rm -r -q --cached --ignore-unmatch -- "$pattern"
    done < <(sed -e '/^[[:space:]]*#/d' -e '/^[[:space:]]*$/d' scripts/sync/exclude.txt)
    tree="$(GIT_INDEX_FILE="$index" git write-tree)"
    rm -f "$index"
    echo "$tree"
}

# A public tip that no sync commit made, and that this repository has not
# imported, holds work an export would erase.
tip_is_unimported() {
    local tip="$1"
    git log -1 --format=%B "$tip" | grep -q '^Synced-From: ' && return 1
    git log --all --grep="^From-Public: $tip" -1 --format=%H | grep -q . && return 1
    return 0
}

main() {
    local parent="" tree commit message
    parent="$(public_tip || true)"
    tree="$(published_tree)"
    if [[ -n "$parent" && "$(git rev-parse "$parent^{tree}")" == "$tree" ]]; then
        echo "export_to_public: the public tree is already this one"
        return 0
    fi
    if [[ -n "$parent" ]] && tip_is_unimported "$parent"; then
        echo "export_to_public: public $BRANCH holds changes not imported yet ($parent);" >&2
        echo "run scripts/sync/import_from_public.sh and merge its branch first" >&2
        return 1
    fi
    message="$(printf 'Update to %s\n\nSynced-From: %s\n' "$(git rev-parse --short "$SRC")" "$SRC")"
    commit="$(GIT_AUTHOR_NAME="${SYNC_AUTHOR_NAME:-nemoOS sync}" GIT_AUTHOR_EMAIL="${SYNC_AUTHOR_EMAIL:-noreply@github.com}" \
              GIT_COMMITTER_NAME="${SYNC_AUTHOR_NAME:-nemoOS sync}" GIT_COMMITTER_EMAIL="${SYNC_AUTHOR_EMAIL:-noreply@github.com}" \
              git commit-tree "$tree" ${parent:+-p "$parent"} -m "$message")"
    if [[ "${SYNC_DRY_RUN:-0}" == 1 ]]; then
        echo "export_to_public: would push $commit"
        return 0
    fi
    git push --quiet "$PUBLIC_URL" "$commit:refs/heads/$BRANCH"
    echo "export_to_public: pushed $commit to $BRANCH"
}

main
