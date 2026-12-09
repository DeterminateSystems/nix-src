# The functional test runner (run-tests.py) installed as `run-tests`, with
# the tools the tests need on its PATH. The `nix` to test is taken from
# PATH or given with `--nix-bin-dir`.
{
  lib,
  stdenv,
  runCommand,
  makeWrapper,
  python3,
  bash,
  coreutils,
  jq,
  git,
  mercurial,
  unixtools,
  busybox-sandbox-shell,
  util-linux,
  systemdMinimal,
}:

runCommand "nix-test-runner"
  {
    nativeBuildInputs = [ makeWrapper ];
    meta.mainProgram = "run-tests";
  }
  ''
    install -D -m 755 ${./run-tests.py} $out/libexec/run-tests.py
    makeWrapper ${lib.getExe python3} $out/bin/run-tests \
      --add-flags $out/libexec/run-tests.py \
      --prefix PATH : ${
        lib.makeBinPath (
          [
            bash
            coreutils
            jq
            git
            mercurial
            # For the OpenTelemetry collector in `otel.sh`.
            python3
            unixtools.script
          ]
          # Linux only, as in package.nix: a static shell for the sandboxing
          # tests, `mount`, `unshare` etc., and `systemd-socket-activate`.
          ++ lib.optionals stdenv.hostPlatform.isLinux [
            busybox-sandbox-shell
            util-linux
            systemdMinimal
          ]
        )
      }
  ''
