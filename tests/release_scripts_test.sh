#!/bin/sh
# release_scripts_test.sh — the Homebrew formula renderer and install.sh,
# offline.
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

# ---- install.sh, offline ----------------------------------------------------
# curl and git are stand-ins on PATH: the "GitHub" they answer for has two
# releases, v0.9.100 (listed first, as the API does) and v0.9.99, and every
# "binary" is a script that prints its version.
fake="$tmp/fakebin"; mkdir -p "$fake"
cat > "$fake/curl" <<'EOF'
#!/bin/sh
url=""; out=""
while [ $# -gt 0 ]; do
    case "$1" in -o) out="$2"; shift 2 ;; -*) shift ;; *) url="$1"; shift ;; esac
done
body() {   # the bytes of an asset, from its URL alone
    v=$(printf '%s' "$1" | sed -nE 's|.*/download/v([0-9.]+)/.*|\1|p')
    if [ -n "${FAKE_BROKEN:-}" ]; then printf '#!/bin/sh\nexit 1\n'
    else printf '#!/bin/sh\necho "xibe %s"\n' "$v"; fi
}
sha() { if command -v sha256sum >/dev/null 2>&1; then sha256sum | awk '{print $1}'; else shasum -a 256 | awk '{print $1}'; fi; }
emit() {
    case "$url" in
        *api.github.com*)
            vs="0.9.100 0.9.99"
            case "$url" in */releases/tags/v*) vs=${url##*/v} ;; esac
            for v in $vs; do
                printf '{"tag_name": "v%s",\n' "$v"
                for a in xibe-linux-x86_64 xibe-linux-aarch64 xibe-linux-i686 xibe-macos-arm64 xibe-macos-x86_64 SHA256SUMS; do
                    printf ' "browser_download_url": "https://github.com/xibe-ai/xibe/releases/download/v%s/%s",\n' "$v" "$a"
                done
                printf '}\n'
            done ;;
        */SHA256SUMS)
            [ -n "${FAKE_NOSUMS:-}" ] && exit 22
            for a in xibe-linux-x86_64 xibe-linux-aarch64 xibe-linux-i686 xibe-macos-arm64 xibe-macos-x86_64; do
                h=$(body "${url%/*}/$a" | sha)
                [ -n "${FAKE_BADSUM:-}" ] && h=$(printf '%064d' 0)
                printf '%s  %s\n' "$h" "$a"
            done ;;
        *) body "$url" ;;
    esac
}
if [ -n "$out" ]; then emit > "$out"; else emit; fi
EOF
printf '#!/bin/sh\nexit 1\n' > "$fake/git"
chmod +x "$fake/curl" "$fake/git"
install_sh() { PATH="$fake:$PATH" sh "$src/install.sh" "$@" >"$tmp/out" 2>&1; }
ver() { "$1/bin/xibe" --version 2>/dev/null || true; }

P="$tmp/p1"; install_sh --prefix "$P" || true
check "installer takes the newest release, not the highest string" '[ "$(ver "$P")" = "xibe 0.9.100" ]'
check "installer links the old command name" '[ -L "$P/bin/agentty" ]'
check "installer leaves nothing staged behind" '[ -z "$(ls -A "$P/bin" | grep -v -x -e xibe -e agentty)" ]'

P="$tmp/p2"; install_sh --prefix "$P" --version v0.9.99 || true
check "installer honours a pinned version" '[ "$(ver "$P")" = "xibe 0.9.99" ]'

P="$tmp/p3"; FAKE_BADSUM=1 install_sh --prefix "$P" && rc=0 || rc=$?
check "a wrong checksum installs nothing" '[ "$rc" != 0 ] && [ ! -e "$P/bin/xibe" ]'

P="$tmp/p4"; FAKE_NOSUMS=1 install_sh --prefix "$P" && rc=0 || rc=$?
check "no checksum file installs nothing" '[ "$rc" != 0 ] && [ ! -e "$P/bin/xibe" ]'
FAKE_NOSUMS=1 install_sh --prefix "$P" --no-verify || true
check "--no-verify installs it anyway" '[ "$(ver "$P")" = "xibe 0.9.100" ]'

# A download that won't run must not cost the install that does. (git is a
# stand-in that fails, so the source-build fallback stops at its first step.)
P="$tmp/p1"; FAKE_BROKEN=1 install_sh --prefix "$P" && rc=0 || rc=$?
check "a binary that won't run leaves the old one" '[ "$rc" != 0 ] && [ "$(ver "$P")" = "xibe 0.9.100" ]'

# Half a script (a dropped connection under `curl | sh`) runs nothing.
P="$tmp/p5"; head -c 6000 "$src/install.sh" | PATH="$fake:$PATH" sh -s -- --prefix "$P" >/dev/null 2>&1 && rc=0 || rc=$?
check "a truncated installer does nothing" '[ "$rc" != 0 ] && [ ! -e "$P" ]'

exit "$fail"
