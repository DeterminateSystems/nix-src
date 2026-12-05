#!/usr/bin/env bash

source common.sh

TODO_NixOS

outPath=$(nix-build dependencies.nix --no-out-link)
drvPath=$(nix path-info --json "$outPath" | jq -r .\""$outPath"\".deriver)

nix-store --export "$outPath" > "$TEST_ROOT"/exp
expectStderr 1 nix nario export "$outPath" | grepQuiet "required argument.*missing"
nix nario export --format 1 "$outPath" > "$TEST_ROOT/exp2"
cmp "$TEST_ROOT/exp" "$TEST_ROOT/exp2"

# shellcheck disable=SC2046
nix-store --export $(nix-store -qR "$outPath") > "$TEST_ROOT"/exp_all

nix nario export --format 1 -r "$outPath" > "$TEST_ROOT"/exp_all2
cmp "$TEST_ROOT/exp_all" "$TEST_ROOT/exp_all2"

if nix-store --export "$outPath" >/dev/full ; then
    echo "exporting to a bad file descriptor should fail"
    exit 1
fi

clearStore

if nix-store --import < "$TEST_ROOT"/exp; then
    echo "importing a non-closure should fail"
    exit 1
fi

clearStore

nix-store --import < "$TEST_ROOT"/exp_all

# shellcheck disable=SC2046
nix-store --export $(nix-store -qR "$outPath") > "$TEST_ROOT"/exp_all2

clearStore

# Regression test: the derivers in exp_all2 are empty, which shouldn't
# cause a failure.
nix-store --import < "$TEST_ROOT"/exp_all2

# Test `nix nario import` on files created by `nix-store --export`.
clearStore
expectStderr 1 nix nario import < "$TEST_ROOT"/exp_all | grepQuiet "lacks a signature"
nix nario import --no-check-sigs < "$TEST_ROOT"/exp_all
nix path-info "$outPath"

# Test `nix nario list`.
nix nario list < "$TEST_ROOT"/exp_all
nix nario list < "$TEST_ROOT"/exp_all | grepQuiet ".*dependencies-input-0.*bytes"
nix nario list -lR < "$TEST_ROOT"/exp_all | grepQuiet "dr-xr-xr-x .*0 $outPath"
nix nario list -lR < "$TEST_ROOT"/exp_all | grepQuiet "lrwxrwxrwx .*0 $outPath/self -> $outPath"
nix nario list -lR < "$TEST_ROOT"/exp_all | grepQuiet -- "-r--r--r-- .*7 $outPath/foobar"

# Test format 2 (including signatures).
nix key generate-secret --key-name my-key > "$TEST_ROOT"/secret
public_key=$(nix key convert-secret-to-public < "$TEST_ROOT"/secret)
nix store sign --key-file "$TEST_ROOT/secret" -r "$outPath"
nix nario export --format 2 -r "$outPath" > "$TEST_ROOT"/exp_all
clearStore
expectStderr 1 nix nario import < "$TEST_ROOT"/exp_all | grepQuiet "lacks a signature"
nix nario import --trusted-public-keys "$public_key" < "$TEST_ROOT"/exp_all
[[ $(nix path-info --json "$outPath" | jq -r .[].signatures[]) =~ my-key: ]]

# Test json listing.
json=$(nix nario list --json -R < "$TEST_ROOT/exp_all")
[[ $(printf "%s" "$json" | jq -r ".paths.\"$outPath\".deriver") = "$drvPath" ]]
[[ $(printf "%s" "$json" | jq -r ".paths.\"$outPath\".contents.type") = directory ]]
[[ $(printf "%s" "$json" | jq -r ".paths.\"$outPath\".contents.entries.foobar.type") = regular ]]
[[ $(printf "%s" "$json" | jq ".paths.\"$outPath\".contents.entries.foobar.size") = 7 ]]

json=$(nix nario list --json < "$TEST_ROOT/exp_all")
[[ $(printf "%s" "$json" | jq -r ".paths.\"$outPath\".deriver") = "$drvPath" ]]
[[ $(printf "%s" "$json" | jq -r ".paths.\"$outPath\".contents.type") = null ]]

# Test that `nix nario import --repair` adds missing signatures to
# paths that are already valid.
nix key generate-secret --key-name other-key > "$TEST_ROOT"/secret2
nix store sign --key-file "$TEST_ROOT/secret2" -r "$outPath"
nix nario export --format 2 -r "$outPath" > "$TEST_ROOT"/exp_all_both
clearStore
nix nario import --trusted-public-keys "$public_key" < "$TEST_ROOT"/exp_all
nix nario import --trusted-public-keys "$public_key" < "$TEST_ROOT"/exp_all_both
[[ ! $(nix path-info --json "$outPath" | jq -r .[].signatures[]) =~ other-key: ]]
nix key generate-secret --key-name untrusted-key > "$TEST_ROOT"/secret3
expectStderr 1 nix nario import --repair --trusted-public-keys "$(nix key convert-secret-to-public < "$TEST_ROOT"/secret3)" < "$TEST_ROOT"/exp_all_both \
    | grepQuiet "lacks a signature"
nix nario import --repair --trusted-public-keys "$public_key" < "$TEST_ROOT"/exp_all_both
sigs=$(nix path-info --json "$outPath" | jq -r .[].signatures[])
[[ $sigs =~ my-key: ]]
[[ $sigs =~ other-key: ]]

# Test that `nix nario import --repair` replaces paths that are
# already valid but have a different NAR hash.
nondet() {
    # shellcheck disable=SC2016
    nix-build --no-out-link -E 'with import '"${config_nix}"'; mkDerivation { name = "nondet"; buildCommand = "date +%s%N > $out"; }'
}
nondetPath=$(nondet)
nix nario export --format 2 "$nondetPath" > "$TEST_ROOT"/nondet.nario
oldContents=$(cat "$nondetPath")
oldHash=$(nix path-info --json "$nondetPath" | jq -r .[].narHash)
nix-store --delete "$nondetPath"
[[ $(nondet) = "$nondetPath" ]]
[[ $(cat "$nondetPath") != "$oldContents" ]]
nix nario import --no-check-sigs < "$TEST_ROOT"/nondet.nario
[[ $(cat "$nondetPath") != "$oldContents" ]]
[[ $(nix path-info --json "$nondetPath" | jq -r .[].narHash) != "$oldHash" ]]
nix nario import --repair --no-check-sigs < "$TEST_ROOT"/nondet.nario
[[ $(cat "$nondetPath") = "$oldContents" ]]
[[ $(nix path-info --json "$nondetPath" | jq -r .[].narHash) = "$oldHash" ]]
