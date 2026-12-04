#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# Brings changes made on the public repository back into this one, as a branch
# of this repository's main that a pull request can merge:
#
#   PUBLIC_URL=<git url of the public repository> ./scripts/sync/import_from_public.sh
#
# The public history is a chain of snapshot commits (export_to_public.sh) with
# contributions on top. The changes since the last snapshot are applied to this
# repository's base branch as one commit that ends in `From-Public: <public
# sha>`; export_to_public.sh reads that to know the changes are in.
#
#   PUBLIC_BRANCH       branch of the public repository (default main)
#   SYNC_BASE           this repository's base branch (default main)
#   SYNC_PUSH=1         push the branch to origin
#   SYNC_PR=1           also open a pull request with gh (needs SYNC_PUSH=1)
#
#===----------------------------------------------------------------------===#
set -euo pipefail
: "${PUBLIC_URL:?PUBLIC_URL is the git url of the public repository}"
BRANCH="${PUBLIC_BRANCH:-main}"
BASE="${SYNC_BASE:-main}"
ROOT="$(git rev-parse --show-toplevel)"
cd "$ROOT"
SYNC_REF="refs/sync/public"

# The last snapshot on the public branch, which is where its contributions start.
last_snapshot() {
    git log --first-parent --grep='^Synced-From: ' -1 --format=%H "$1"
}

main() {
    local tip base_commit snapshot branch authors
    git fetch --quiet --no-tags "$PUBLIC_URL" "+refs/heads/$BRANCH:$SYNC_REF"
    tip="$(git rev-parse "$SYNC_REF^{commit}")"
    if git log -1 --format=%B "$tip" | grep -q '^Synced-From: '; then
        echo "import_from_public: nothing to import"
        return 0
    fi
    if git log --all --grep="^From-Public: $tip" -1 --format=%H | grep -q .; then
        echo "import_from_public: $tip is already imported"
        return 0
    fi
    snapshot="$(last_snapshot "$tip")"
    [[ -n "$snapshot" ]] || { echo "import_from_public: no snapshot commit in public $BRANCH" >&2; return 1; }
    base_commit="$(git rev-parse --verify "$BASE^{commit}")"
    branch="sync/from-public-$(git rev-parse --short "$tip")"
    git switch --quiet -C "$branch" "$base_commit"
    if ! git diff --binary "$snapshot" "$tip" | git apply --index --3way; then
        git reset --quiet --hard "$base_commit"
        git switch --quiet - 2>/dev/null || true
        echo "import_from_public: the public changes do not apply to $BASE; apply them by hand" >&2
        return 1
    fi
    authors="$(git log --format='Co-authored-by: %an <%ae>' "$snapshot..$tip" | sort -u)"
    git commit --quiet -m "$(printf 'Import public changes up to %s\n\nFrom-Public: %s\n\n%s\n' "$(git rev-parse --short "$tip")" "$tip" "$authors")"
    echo "import_from_public: committed $(git rev-parse HEAD) on $branch"
    if [[ "${SYNC_PUSH:-0}" == 1 ]]; then
        git push --quiet origin "$branch"
        if [[ "${SYNC_PR:-0}" == 1 ]]; then
            gh pr create --base "$BASE" --head "$branch" \
                --title "Import public changes up to $(git rev-parse --short "$tip")" \
                --body "Changes made on the public repository since its last snapshot. Merging this lets the next export carry them."
        fi
    fi
}

main
