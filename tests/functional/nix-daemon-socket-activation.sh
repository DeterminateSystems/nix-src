#!/usr/bin/env bash

source common.sh

# Test `nix daemon --for-socket-activation`, which handles a single
# connection passed to it by systemd socket activation with `Accept=yes`
# (as in `nix-worker@.service`).

[[ $(type -p systemd-socket-activate) ]] || skipTest "systemd-socket-activate is not available"

expectStderr 1 nix daemon --for-socket-activation | grepQuiet "no connection was passed through socket activation"
expectStderr 1 nix daemon --for-socket-activation --stdio | grepQuiet "incompatible"

sockpath="$TEST_ROOT/socket-activated"
daemon="$TEST_ROOT/socket-activated-daemon"

# Start a daemon for every connection to $sockpath.
startSocketActivation() {
  # systemd-socket-activate doesn't pass on our environment, so restore
  # it in a wrapper.
  {
    echo "#!$BASH"
    export -p
    # shellcheck disable=SC2016
    echo 'exec nix --log-format raw daemon --for-socket-activation "$@"'
  } > "$daemon"
  chmod +x "$daemon"

  rm -f "$sockpath"
  systemd-socket-activate --accept --listen="$sockpath" "$daemon" "$@" 2>> "$TEST_ROOT/socket-activation-log" &
  socketActivationPid=$!
  for ((i = 0; i < 60; i++)); do
    if [[ -S $sockpath ]]; then
      break
    fi
    sleep 0.1
  done
}

stopSocketActivation() {
  kill "$socketActivationPid"
  wait "$socketActivationPid" || true
}

# The whole matrix of ways to override trust, as in
# `nix-daemon-acceptor-trust.sh`.
cases=(
  ""
  "--default-trust"
  "--force-untrusted"
  "--force-trusted"
)

testAllCombinations() {
  local ambientTrust expectedTrust actualTrust

  if isTrustedByAmbientStore; then
    ambientTrust=1
  else
    ambientTrust=0
  fi

  for mode in "${cases[@]}"; do
    # In all other cases the trust level must match that of the ambient store.
    if [[ "$mode" == --force-untrusted ]]; then
      expectedTrust=0
    else
      expectedTrust=$ambientTrust
    fi

    # shellcheck disable=SC2086
    startSocketActivation $mode

    if NIX_REMOTE="unix://$sockpath" isTrustedByAmbientStore; then
      actualTrust=1
    else
      actualTrust=0
    fi

    stopSocketActivation

    ((expectedTrust == actualTrust))
  done
}

testAllCombinations
if ! isTestOnNixOS; then
  # First as trusted user.
  startDaemon
  testAllCombinations
  # And now as an untrusted user.
  sed -i -e '/^trusted-users =/d' "$test_nix_conf"
  restartDaemon
  testAllCombinations
  killDaemon
fi

# Clients that aren't allowed to connect are told so.
startSocketActivation --option allowed-users nobody --option trusted-users nobody
expectStderr 1 nix store info --store "unix://$sockpath" | grepQuiet "access denied by the Nix daemon"
stopSocketActivation
