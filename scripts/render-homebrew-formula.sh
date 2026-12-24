#!/bin/sh
# render-homebrew-formula.sh — write the Homebrew formula for one release.
#
#   render-homebrew-formula.sh VERSION SHA256SUMS PUBLISHED_FORMULA > xibe.rb
#
# VERSION            the release being published, e.g. 0.9.85
# SHA256SUMS         that release's checksum file
# PUBLISHED_FORMULA  the formula the tap serves now (may not exist)
#
# Used by release.yml, release-macos-intel.yml's reconcile and
# reconcile-manifests.yml, so the three cannot render it differently.
#
# The Intel Mac binary is built by its own workflow and lands hours after
# the rest. Until it is in SHA256SUMS the formula keeps Intel Macs on the
# PREVIOUS release's binary (its version, URL and hash, read from the
# published formula). Leaving the Intel block out instead gave that platform
# a formula with no URL, which Homebrew refuses to load at all: "formula
# requires at least a URL", on every brew command that touches the tap.

set -eu

V="$1"
SUMS="$2"
OLD="${3:-}"
here=$(cd "$(dirname "$0")" && pwd)
tpl="$here/../packaging/homebrew/xibe.rb"

sum_for() {
    s=$(awk -v f="$1" '$2==f {print $1}' "$SUMS")
    [ -n "$s" ] || { echo "render-homebrew-formula: $1 missing from SHA256SUMS" >&2; exit 1; }
    printf '%s' "$s"
}

# Into variables first: a failing $(sum_for ...) inside sed's arguments is
# not caught by set -e, and a formula was once published whose sha256 lines
# were the error text.
LX=$(sum_for xibe-linux-x86_64)
LA=$(sum_for xibe-linux-aarch64)
MA=$(sum_for xibe-macos-arm64)

body=$(cat "$tpl")
if awk '$2=="xibe-macos-x86_64" {f=1} END {exit !f}' "$SUMS"; then
    MX=$(sum_for xibe-macos-x86_64)
else
    MX=""
    OV=""; OS=""
    if [ -n "$OLD" ] && [ -f "$OLD" ]; then
        blk=$(awk '/on_macos do/ {m=1} m && /on_intel do/ {f=1} f {print} f && /^    end/ {exit}' "$OLD")
        OS=$(printf '%s\n' "$blk" | sed -nE 's/.*sha256 "([0-9a-f]{64})".*/\1/p' | head -n1)
        OV=$(printf '%s\n' "$blk" | sed -nE 's/.*version "([0-9.]+)".*/\1/p' | head -n1)
        [ -n "$OV" ] || OV=$(sed -nE 's/^  version "([0-9.]+)".*/\1/p' "$OLD" | head -n1)
    fi
    if [ -n "$OS" ] && [ -n "$OV" ] && [ "$OV" != "$V" ]; then
        echo "render-homebrew-formula: xibe-macos-x86_64 $V is not built yet; Intel Macs stay on $OV" >&2
        body=$(printf '%s\n' "$body" | awk -v v="$OV" -v s="$OS" '
            /on_macos do/ {m=1}
            m && /on_intel do/ {
                print
                print "      # The Intel Mac build of this release is still running. Until it"
                print "      # lands this is the previous one, so the formula stays loadable."
                print "      version \"" v "\""
                print "      url \"https://github.com/xibe-ai/xibe/releases/download/v" v "/xibe-macos-x86_64\""
                print "      sha256 \"" s "\""
                skip=1; next
            }
            skip && /^    end/ {skip=0}
            skip {next}
            {print}')
    else
        # Nothing to fall back to (first release with an Intel build, or the
        # published formula has none): leave Intel Macs out, as before.
        echo "render-homebrew-formula: xibe-macos-x86_64 $V is not built yet and there is no earlier Intel pin" >&2
        body=$(printf '%s\n' "$body" | sed -e '/on_intel do/{N;/xibe-macos-x86_64/{N;N;d;};}')
    fi
fi

out=$(printf '%s\n' "$body" | sed \
    -e "s/^  version \".*\"/  version \"$V\"/" \
    -e "s|@LINUX_X86_64_SHA256@|$LX|g" \
    -e "s|@LINUX_AARCH64_SHA256@|$LA|g" \
    -e "s|@MACOS_X86_64_SHA256@|$MX|g" \
    -e "s|@MACOS_ARM64_SHA256@|$MA|g")

if printf '%s\n' "$out" | grep -q -E '@[A-Z0-9_]+_SHA256@|sha256 ""'; then
    echo "render-homebrew-formula: formula has unresolved hashes; not publishing" >&2
    exit 1
fi
printf '%s\n' "$out"
