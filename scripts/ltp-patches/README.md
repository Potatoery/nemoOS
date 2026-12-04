# Changes to LTP

Each `.patch` changes a file of the Linux Test Project, so it follows that
file's license (`SPDX-License-Identifier` in its first lines): **GPL-2.0-or-later**
for `keyctl01.c`. The rest of this repository is Apache-2.0 (see the README's
License section).

The build applies them to the copy it extracts from `ltp/`
(`scripts/image/build_alpine_rootfs.sh`); the submodule stays upstream's own
commit.
