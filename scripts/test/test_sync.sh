#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Jeongcheol, Kim
#===----------------------------------------------------------------------===#
#
# The private/public sync, on throwaway repositories: an export that sends the
# tree and no history, leaves excluded paths out, refuses to erase an unimported
# contribution, and an import that brings the contribution back so the next
# export carries it.
#
#   ./scripts/test/test_sync.sh
#
#===----------------------------------------------------------------------===#
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
export GIT_AUTHOR_NAME=Owner GIT_AUTHOR_EMAIL=owner@example.org
export GIT_COMMITTER_NAME=Owner GIT_COMMITTER_EMAIL=owner@example.org

fail() { echo "FAIL: $*" >&2; exit 1; }
check() { local what="$1"; shift; "$@" || fail "$what"; echo "ok: $what"; }
public_file() { git --git-dir="$TMP/public.git" show "main:$1" 2>/dev/null; }
public_tree() { git --git-dir="$TMP/public.git" rev-parse main^{tree}; }
public_count() { git --git-dir="$TMP/public.git" rev-list --count main; }

git init -q --bare -b main "$TMP/public.git"
git init -q -b main "$TMP/private"
cd "$TMP/private"
mkdir -p scripts/sync
cp "$ROOT/scripts/sync/exclude.txt" scripts/sync/
echo one > a.txt
echo two > b.txt
git add -A
git update-index --add --cacheinfo 160000,1111111111111111111111111111111111111111,sub
git commit -q -m "private history one"
echo more >> a.txt
git add a.txt && git commit -q -m "private history two"
export PUBLIC_URL="$TMP/public.git"
EXPORT="$ROOT/scripts/sync/export_to_public.sh"
IMPORT="$ROOT/scripts/sync/import_from_public.sh"

"$EXPORT" >/dev/null
check "the first export is one commit with no private history" test "$(public_count)" = 1
check "the public tree is the private tree" test "$(public_tree)" = "$(git rev-parse HEAD^{tree})"
check "a submodule pointer comes along" test "$(git --git-dir="$TMP/public.git" ls-tree main sub | cut -c1-6)" = 160000
MESSAGE="$(git --git-dir="$TMP/public.git" log -1 --format=%B main)"
check "the message names the private commit" grep -q "^Synced-From: $(git rev-parse HEAD)$" <<<"$MESSAGE"
OUTPUT="$("$EXPORT")"
check "an export with nothing new does nothing" grep -q 'already' <<<"$OUTPUT"

echo secret > secret.txt
echo secret.txt >> scripts/sync/exclude.txt
git add secret.txt scripts/sync/exclude.txt && git commit -q -m "an excluded file"
"$EXPORT" >/dev/null
check "an excluded path is not published" test -z "$(public_file secret.txt)"

git clone -q "$TMP/public.git" "$TMP/contrib"
(cd "$TMP/contrib" && echo "fix by Alice" >> b.txt &&
    GIT_AUTHOR_NAME=Alice GIT_AUTHOR_EMAIL=alice@example.org git commit -q -a -m "Alice's fix" &&
    git push -q origin main)
if "$EXPORT" >/dev/null 2>&1; then fail "an export erased an unimported contribution"; fi
echo "ok: an export refuses while a contribution is not imported"

echo private-only >> a.txt
git add a.txt && git commit -q -m "private work meanwhile"
"$IMPORT" >/dev/null
check "the import makes a branch" git rev-parse --verify -q sync/from-public-"$(git --git-dir="$TMP/public.git" rev-parse --short main)" >/dev/null
check "it carries the contribution" grep -q "fix by Alice" b.txt
MESSAGE="$(git log -1 --format=%B)"
check "it records where it came from" grep -q "^From-Public: $(git --git-dir="$TMP/public.git" rev-parse main)$" <<<"$MESSAGE"
check "it credits the contributor" grep -q '^Co-authored-by: Alice <alice@example.org>$' <<<"$MESSAGE"
IMPORT_BRANCH="$(git rev-parse --abbrev-ref HEAD)"
git switch -q main
git merge -q --no-edit "$IMPORT_BRANCH"

"$EXPORT" >/dev/null
check "the export carries the private work" test "$(public_file a.txt)" = "$(cat a.txt)"
check "and still leaves the excluded file out" test -z "$(public_file secret.txt)"
CONTENT="$(public_file b.txt)"
check "the contribution is in the public tree" grep -q "fix by Alice" <<<"$CONTENT"
"$IMPORT" | grep -q 'nothing to import' || fail "the import found something after an export"
echo "ok: nothing to import after an export"
echo "test_sync: passed"
