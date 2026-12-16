#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# ci/promote.sh SOURCE DESTINATION - fast-forward DESTINATION to SOURCE.
#
# The branches are a ladder (docs/branches.md): `experimental` collects merged
# pull requests, `testing` is the same history once it compiles, `main` once it
# also passes the works gate.  Each promotion is a fast-forward, so `main` is
# always an ancestor of `testing`, which is always an ancestor of
# `experimental`; the histories never diverge.
#
# Refuses when DESTINATION has a commit SOURCE does not (someone pushed
# directly).  Run from a checkout with a credential that may push, after
# `actions/checkout` has fetched the branches.
set -euo pipefail

src="${1:?usage: ci/promote.sh SOURCE DESTINATION}"
dst="${2:?usage: ci/promote.sh SOURCE DESTINATION}"

git fetch --no-tags origin \
	"+refs/heads/$src:refs/remotes/origin/$src" \
	"+refs/heads/$dst:refs/remotes/origin/$dst"

if git merge-base --is-ancestor "origin/$src" "origin/$dst"; then
	echo "promote: $dst already contains $src; nothing to do"
	exit 0
fi
if ! git merge-base --is-ancestor "origin/$dst" "origin/$src"; then
	echo "promote: $dst has commits not in $src; refusing a non-fast-forward" >&2
	echo "promote: rebase or merge $dst into $src and push that first" >&2
	exit 1
fi

sha=$(git rev-parse --short "origin/$src")
git push origin "refs/remotes/origin/$src:refs/heads/$dst"
echo "promote: $src -> $dst ($sha)"