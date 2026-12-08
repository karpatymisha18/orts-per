#!/usr/bin/env bash
# Announces a version release on Discord: one embed with the title, the
# opening paragraph of the version's CHANGELOG section, its "### Коротко"
# subsection as written ("В игре", "Технически"; without it, each
# subsection's items' heads), the version, the date and the archive
# (.github/scripts/discord_announce.py builds it).
#   discord-announce.sh <tag> [--dry-run] [--test]
# The webhook is DISCORD_WEBHOOK_URL (a repository secret: the URL itself is
# the secret, it is never printed). --dry-run prints the message instead;
# --test marks it as a trial (for a test channel), and works for a version
# not released yet.
set -euo pipefail
tag="$1"
shift
dry=0
extra=()
for arg in "$@"; do
    case "$arg" in
        --dry-run) dry=1 ;;
        --test) extra+=(--test) ;;
        *) echo "Unknown option: $arg" >&2; exit 2 ;;
    esac
done
repo="${GITHUB_REPOSITORY:-SmileDoge/openRTS}"
url="https://github.com/$repo/releases/tag/$tag"
download="https://github.com/$repo/releases/download/$tag/openRTS-windows-x64-$tag.zip"
# The date of the version: its tag's commit; a version not tagged yet has
# no release (the links go to the releases page) and today's date.
if when=$(git log -1 --format=%ct "refs/tags/$tag" 2>/dev/null) && [ -n "$when" ]; then
    :
else
    when=$(date +%s)
    url="https://github.com/$repo/releases"
    extra+=(--unreleased)
fi
py=python3
"$py" -c '' 2>/dev/null || py=python
payload=$("$py" .github/scripts/discord_announce.py "$tag" "$url" "$download" "$when" "${extra[@]}")
if [ "$dry" = 1 ]; then
    printf '%s\n' "$payload"
    exit 0
fi
: "${DISCORD_WEBHOOK_URL:?DISCORD_WEBHOOK_URL is not set}"
printf '%s' "$payload" | curl -fsS -H 'Content-Type: application/json; charset=utf-8' --data-binary @- "$DISCORD_WEBHOOK_URL" > /dev/null
echo "Announced $tag on Discord."
