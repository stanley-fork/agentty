#!/bin/sh
# release_scripts_test.sh — the Homebrew formula renderer, offline.
#
#   release_scripts_test.sh <source-dir>
#
# The Intel Mac binary lands hours after the rest of a release. While it is
# missing the formula must still load on an Intel Mac, which means keeping
# that platform on the previous release rather than leaving it without a URL.

set -eu
src="$1"
render="$src/scripts/render-homebrew-formula.sh"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fail=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi; }

h() { printf '%064d' "$1"; }
sums() {   # sums <seed> [intel]
    printf '%s  xibe-linux-x86_64\n%s  xibe-linux-aarch64\n%s  xibe-macos-arm64\n' \
        "$(h "$1"1)" "$(h "$1"2)" "$(h "$1"3)"
    [ "${2:-}" = intel ] && printf '%s  xibe-macos-x86_64\n' "$(h "$1"4)"
    return 0
}
intel_block() { awk '/on_macos do/ {m=1} m && /on_intel do/ {f=1} f {print} f && /^    end/ {exit}' "$1"; }

# A complete release: every platform at this version, by interpolated URL.
sums 84 intel > "$tmp/s84"
sh "$render" 0.9.84 "$tmp/s84" /nonexistent > "$tmp/f84.rb"
check "complete release pins all four hashes" \
    '[ "$(grep -c "sha256 \"[0-9]\{64\}\"" "$tmp/f84.rb")" = 4 ]'
check "complete release has no per-platform version" \
    '[ "$(grep -c "version \"" "$tmp/f84.rb")" = 1 ]'

# The next release, Intel not built yet: Intel Macs stay on 0.9.84.
sums 85 > "$tmp/s85"
sh "$render" 0.9.85 "$tmp/s85" "$tmp/f84.rb" > "$tmp/f85.rb" 2>/dev/null
check "formula is at the new version" 'grep -q "^  version \"0.9.85\"" "$tmp/f85.rb"'
check "Intel Macs keep the previous version" 'intel_block "$tmp/f85.rb" | grep -q "version \"0.9.84\""'
check "Intel Macs keep the previous URL" \
    'intel_block "$tmp/f85.rb" | grep -q "download/v0.9.84/xibe-macos-x86_64"'
check "Intel Macs keep the previous hash" 'intel_block "$tmp/f85.rb" | grep -q "$(h 844)"'
check "every platform still has a URL" '[ "$(grep -c "^      url " "$tmp/f85.rb")" = 4 ]'

# Rendering again in the same window changes nothing.
sh "$render" 0.9.85 "$tmp/s85" "$tmp/f85.rb" > "$tmp/f85b.rb" 2>/dev/null
check "re-render in the window is stable" 'cmp -s "$tmp/f85.rb" "$tmp/f85b.rb"'

# A second release before the first one's Intel build lands: still 0.9.84.
sums 86 > "$tmp/s86"
sh "$render" 0.9.86 "$tmp/s86" "$tmp/f85.rb" > "$tmp/f86.rb" 2>/dev/null
check "a second release keeps the last built Intel version" \
    'intel_block "$tmp/f86.rb" | grep -q "version \"0.9.84\""'

# The Intel binary lands: back to the plain block at the new version.
sums 85 intel > "$tmp/s85i"
sh "$render" 0.9.85 "$tmp/s85i" "$tmp/f85.rb" > "$tmp/f85i.rb"
check "Intel landing drops the pin" '! intel_block "$tmp/f85i.rb" | grep -q "version \""'
check "Intel landing pins the new hash" 'intel_block "$tmp/f85i.rb" | grep -q "$(h 854)"'

# No earlier formula to fall back to: the block is left out, never empty.
sh "$render" 0.9.85 "$tmp/s85" /nonexistent > "$tmp/fnone.rb" 2>/dev/null
check "no fallback leaves no empty hash" '! grep -q "sha256 \"\"" "$tmp/fnone.rb"'

# A release missing a core binary is not published at all.
grep -v macos-arm64 "$tmp/s85" > "$tmp/sbad"
check "missing core binary fails" '! sh "$render" 0.9.85 "$tmp/sbad" "$tmp/f84.rb" >/dev/null 2>&1'

exit "$fail"
