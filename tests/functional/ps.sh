#!/usr/bin/env bash

source common.sh

TODO_NixOS

needLocalStore "the active-builds directory is per-store"

clearStore

# Two FIFOs: the builder writes to "started" once it is running, and
# reads from "finish" to know when to exit.
started=$TEST_ROOT/nix-ps-started.fifo
finish=$TEST_ROOT/nix-ps-finish.fifo
mkfifo "$started"
mkfifo "$finish"

# Start a build in the background that blocks until we tell it to finish.
nix-build --max-silent-time 60 -o "$TEST_ROOT/result" -E "
  with import ${config_nix};
  mkDerivation {
    name = \"nix-ps-test\";
    buildCommand = ''
      sleep 600 > /dev/null 2>&1 &
      sleep 1
      echo started > $started
      read line < $finish
      mkdir \$out
    '';
  }" >"$TEST_ROOT/nix-ps-build.out" 2>&1 &
buildPid=$!

# Wait for the build to signal that it has started.
read -r _ < "$started"

# The build is now blocked on $finish. Check that `nix ps` sees it and
# the backgrounded `sleep 600` child process.
out=$(nix ps)
echo "$out"
echo "$out" | grepQuiet 'nix-ps-test.drv'
echo "$out" | grepQuiet 'sleep 600'
echo "$out" | grepQuiet 'RSS'

# Check the JSON output as well.
json=$(nix ps --json)
echo "$json" | jq -e 'length == 1' >/dev/null
echo "$json" | jq -e '.[0].derivation | test("nix-ps-test\\.drv$")' >/dev/null
echo "$json" | jq -e '.[0].mainPid | type == "number"' >/dev/null
echo "$json" | jq -e '[.[0].processes[].argv | join(" ")] | any(. | test("bash"))' >/dev/null
echo "$json" | jq -e '[.[0].processes[].argv | join(" ")] | any(. | test("sleep 600"))' >/dev/null
echo "$json" | jq -e '.[0].processes | length == 2' >/dev/null
echo "$json" | jq -e '.[0] | has("rss")' >/dev/null
# This is empty without cgroups.
echo "$json" | jq -e '.[0].resourceUsage | type == "object"' >/dev/null
echo "$json" | jq -e '.[0].processes | all(.rss | type == "number" and . > 0)' >/dev/null

# `nix top` requires a terminal.
expectStderr 1 nix top < /dev/null | grepQuiet "requires a terminal"

# Run `nix top` on a pseudo-terminal, quitting it after a few seconds.
if type -p script >/dev/null && script -e -q -c true /dev/null; then
  out=$( (sleep 3; printf q) | timeout 60 script -e -q -c 'stty cols 300 rows 50; nix top' /dev/null)
  echo "$out"
  echo "$out" | grepQuiet 'nix-ps-test.drv'
  echo "$out" | grepQuiet 'sleep 600'
  echo "$out" | grepQuiet '%CPU'

  # Ctrl-Z suspends `nix top`, after which `fg` resumes it. Use job control so that the shell regains control
  # when `nix top` stops.
  out=$( (sleep 3; printf '\x1a'; sleep 3; printf q) \
    | timeout 60 script -e -q -c "bash -c 'set -m; stty cols 300 rows 50; nix top; echo nix-top-stopped; fg'" /dev/null)
  echo "$out"
  echo "$out" | grepQuiet nix-top-stopped
  # It left the alternate screen before stopping, and re-entered it after being resumed.
  [[ $(echo "$out" | grep -oF $'\e[?1049l' | wc -l) -ge 2 ]]
  [[ $(echo "$out" | grep -oF $'\e[?1049h' | wc -l) -ge 2 ]]
else
  echo "script is not available or not GNU-like, so we skip testing 'nix top'"
fi

# Release the build and wait for it to finish successfully.
echo "done" > "$finish"
wait "$buildPid"

# After the build finishes, `nix ps` should be empty again.
nix ps --json | jq -e 'length == 0' >/dev/null
