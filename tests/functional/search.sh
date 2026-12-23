#!/usr/bin/env bash

source common.sh

# `nix search` only supports flakes, so wrap search.nix in one.
flakeDir=$TEST_ROOT/search-flake
mkdir -p "$flakeDir"
cp search.nix "${config_nix}" "$flakeDir/"
cat > "$flakeDir/flake.nix" <<EOF
{
  outputs = { self }: {
    legacyPackages.$system = import ./search.nix;
  };
}
EOF
flake="path:$flakeDir"

expectStderr 1 nix search -f search.nix '' ^ | grepQuiet "only supports flakes"

(( $(nix search "$flake" hello | wc -l) > 0 ))

# Check descriptions are searched
(( $(nix search "$flake" broken | wc -l) > 0 ))

# Check search that matches nothing
(( $(nix search "$flake" nosuchpackageexists | wc -l) == 0 ))

# Search for multiple arguments
(( $(nix search "$flake" hello empty | wc -l) == 2 ))

# Multiple arguments will not exist
(( $(nix search "$flake" hello broken | wc -l) == 0 ))

# No regex should return an error
(( $(nix search "$flake" | wc -l) == 0 ))

## Search expressions

# Check that empty search string matches all
nix search "$flake" ^ | grepQuiet foo
nix search "$flake" ^ | grepQuiet bar
nix search "$flake" ^ | grepQuiet hello

## Tests for multiple regex/match highlighting

e=$'\x1b' # grep doesn't support \e, \033 or even \x1b
# Highlighting is only added on a terminal, or when forced
(( $(nix search "$flake" 'oo' | grep -c "$e") == 0 ))
export CLICOLOR_FORCE=1
# Multiple overlapping regexes
(( $(nix search "$flake" 'oo' 'foo' 'oo' | grep -c "$e\[32;1mfoo$e\\[0;1m") == 1 ))
(( $(nix search "$flake" 'broken b' 'en bar' | grep -c "$e\[32;1mbroken bar$e\\[0m") == 1 ))

# Multiple matches
# Searching for 'o' should yield the 'o' in 'broken bar', the 'oo' in foo and 'o' in hello
(( $(nix search "$flake" 'o' | grep -Eoc "$e\[32;1mo{1,2}$e\[(0|0;1)m") == 3 ))
# Searching for 'b' should yield the 'b' in bar and the two 'b's in 'broken bar'
# NOTE: This does not work with `grep -c` because it counts the two 'b's in 'broken bar' as one matched line
(( $(nix search "$flake" 'b' | grep -Eo "$e\[32;1mb$e\[(0|0;1)m" | wc -l) == 3 ))
unset CLICOLOR_FORCE

## Tests for --exclude
(( $(nix search "$flake" ^ -e hello | grep -c hello) == 0 ))

(( $(nix search "$flake#foo" ^ --exclude 'foo|bar' | grep -Ec 'foo|bar') == 0 ))
(( $(nix search "$flake#foo" ^ -e foo --exclude bar | grep -Ec 'foo|bar') == 0 ))
[[ $(nix search "$flake" ^ -e bar --json | jq -c 'keys') == "[\"legacyPackages.$system.foo\",\"legacyPackages.$system.hello\"]" ]]
