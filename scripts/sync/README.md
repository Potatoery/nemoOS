# Private and public repositories

The private repository is the source of truth. The public one holds only
snapshots of its tree, one commit per sync, with none of the private history.
Changes made on the public side come back to the private one as a pull request.

```
private main ──export_to_public.sh──▶ public main   (one snapshot commit per push)
private main ◀──import_from_public.sh── public main  (a pull request per contribution)
```

The same files are in both repositories. Each workflow does something only
where the repository variable `SYNC_ROLE` says so, so on the other side it is
skipped.

## Setup

1. Create the public repository, empty (no README or LICENSE).
2. On the **private** repository, under Settings → Secrets and variables →
   Actions, add the variables `SYNC_ROLE` = `private` and `PUBLIC_REPO` =
   `owner/public-name`, and the secret `PUBLIC_REPO_TOKEN`: a fine-grained token
   limited to the public repository with *Contents: read and write*. Under
   Settings → Actions → General, allow Actions to create pull requests.
3. On the **public** repository, add the variables `SYNC_ROLE` = `public` and
   `PRIVATE_REPO` = `owner/private-name`, and the secret `PRIVATE_REPO_TOKEN`: a
   fine-grained token limited to the private repository with *Contents: read and
   write* (it sends `repository_dispatch`). Skipping this loses nothing; the
   private side polls every six hours.
4. Run "Sync to public" once by hand. The first run creates the public `main`.

What stays private is listed in `scripts/sync/exclude.txt`.

## How it stays consistent

* Every public snapshot ends in `Synced-From: <private sha>`. The public tree is
  the private tree at that commit, minus the excluded paths.
* A change made on the public side is a commit without that line. The import
  applies everything since the last snapshot to a branch of private `main`,
  records the public tip in `From-Public: <sha>`, and credits the authors.
* An export refuses while the public tip holds a change not yet imported, since
  a snapshot would erase it. Once the pull request is merged the export carries
  the change, and an import finds nothing to do.
* If the public changes do not apply to private `main`, the import stops with a
  message and the changes are applied by hand.

`scripts/test/test_sync.sh` runs all of this on throwaway repositories.
