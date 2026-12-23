#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# ci/merge-window.sh open|close - mark and record a merge window.
#
# Merge windows open three times a month (the 1st, 11th and 21st by the
# scheduled workflow) and close two days later.  During a window maintainers
# merge ready pull requests into `experimental`; this script does not merge
# anything, it makes the window visible: an issue that lists the ready pull
# requests and a label on each one.  See docs/branches.md.
#
# Needs `gh` authenticated with write access to issues and pull requests
# (GITHUB_TOKEN in the workflow is enough).
set -euo pipefail

mode="${1:?usage: ci/merge-window.sh open|close}"
base="${BASE:-experimental}"
label="${LABEL:-merge-window}"
repo="${GITHUB_REPOSITORY:-$(gh repo view --json nameWithOwner -q .nameWithOwner)}"
today="$(date -u +%Y-%m-%d)"

# `all` over an empty list is true, so a pull request with no checks counts as
# ready.  A rollup entry is a CheckRun (`conclusion`) or a StatusContext
# (`state`); pending is not success.
ready_filter='
  .[]
  | select(.mergeable == "MERGEABLE")
  | select(all(.statusCheckRollup[]?;
      (.conclusion // .state) as $s
      | $s == "SUCCESS" or $s == "NEUTRAL" or $s == "SKIPPED"))
  | "\(.number)\t\(.title)"
'

ready_prs() {
	gh pr list --repo "$repo" --base "$base" --state open --limit 100 \
		--json number,title,mergeable,statusCheckRollup \
		--jq "$ready_filter"
}

open_window() {
	gh label create "$label" --repo "$repo" --force \
		--color "0E8A16" \
		--description "A merge window is open; ready PRs land in experimental" \
		>/dev/null 2>&1 || true

	local prs issue body=""
	prs=$(ready_prs)
	issue=$(gh issue list --repo "$repo" --label "$label" --state open \
		--limit 1 --json number --jq '.[0].number // empty')

	if [ -n "$prs" ]; then
		while IFS=$'\t' read -r n title; do
			[ -n "$n" ] || continue
			body+="- #$n $title"$'\n'
			gh pr edit "$n" --repo "$repo" --add-label "$label" \
				>/dev/null 2>&1 || true
			gh pr comment "$n" --repo "$repo" --body \
				"Merge window open ($today): this PR is ready and is collected for \`$base\`." \
				>/dev/null 2>&1 || true
		done <<< "$prs"
		body="Merge window opened $today. Ready pull requests into \`$base\`:"$'\n\n'"$body"
	else
		body="Merge window opened $today. No pull request into \`$base\` is ready yet."
	fi

	if [ -n "$issue" ]; then
		gh issue comment "$issue" --repo "$repo" --body "$body"
	else
		gh issue create --repo "$repo" --title "Merge window $today" \
			--label "$label" --body "$body"
	fi
	echo "merge-window: open ($today)"
}

close_window() {
	local issues n
	issues=$(gh issue list --repo "$repo" --label "$label" --state open \
		--limit 20 --json number --jq '.[].number')
	for n in $issues; do
		gh issue comment "$n" --repo "$repo" --body \
			"Merge window closed. Further changes wait for the next window." \
			>/dev/null 2>&1 || true
		gh issue close "$n" --repo "$repo" >/dev/null 2>&1 || true
	done

	gh pr list --repo "$repo" --label "$label" --state open --limit 100 \
		--json number --jq '.[].number' |
	while read -r n; do
		[ -n "$n" ] || continue
		gh pr edit "$n" --repo "$repo" --remove-label "$label" \
			>/dev/null 2>&1 || true
		gh pr comment "$n" --repo "$repo" --body \
			"Merge window closed ($today)." >/dev/null 2>&1 || true
	done
	echo "merge-window: closed ($today)"
}

case "$mode" in
	open) open_window ;;
	close) close_window ;;
	*) echo "usage: ci/merge-window.sh open|close" >&2; exit 2 ;;
esac