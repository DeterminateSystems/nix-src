# Verify that Linux builds cannot create setuid or setgid binaries.

{
  lib,
  config,
  nixpkgs,
  ...
}:

let
  pkgs = config.nodes.machine.nixpkgs.pkgs;

  # A prebuilt static 32-bit busybox.
  # This lets the test make 32-bit syscalls without a build of the i686-linux stdenv.
  busybox32 = pkgs.fetchurl {
    url = "https://busybox.net/downloads/binaries/1.35.0-i686-linux-musl/busybox";
    hash = "sha256-lLCkkjHcWE8W8YKgxp7A63o4eIK3go+Q9tocXirgSGg=";
    executable = true;
  };

in
{
  name = "setuid";

  nodes.machine =
    {
      config,
      lib,
      pkgs,
      ...
    }:
    {
      virtualisation.writableStore = true;
      nix.settings.substituters = lib.mkForce [ ];
      nix.nixPath = [ "nixpkgs=${lib.cleanSource pkgs.path}" ];
      virtualisation.additionalPaths = [
        pkgs.stdenvNoCC
        busybox32
      ];
    };

  testScript =
    { nodes }:
    ''
      # fmt: off
      start_all()

      # Copying to /tmp should succeed.
      machine.succeed(r"""
      nix-build --no-sandbox -E '(with import <nixpkgs> {}; runCommand "foo" {} "
        mkdir -p $out
        cp ${pkgs.coreutils}/bin/id /tmp/id
      ")'
      """.strip())

      machine.succeed('[[ $(stat -c %a /tmp/id) = 555 ]]')

      machine.succeed("rm /tmp/id")

      # Creating a setuid binary should fail.
      machine.fail(r"""
      nix-build --no-sandbox -E '(with import <nixpkgs> {}; runCommand "foo" {} "
        mkdir -p $out
        cp ${pkgs.coreutils}/bin/id /tmp/id
        chmod 4755 /tmp/id
      ")'
      """.strip())

      machine.succeed('[[ $(stat -c %a /tmp/id) = 555 ]]')

      machine.succeed("rm /tmp/id")

      # Creating a setgid binary should fail.
      machine.fail(r"""
      nix-build --no-sandbox -E '(with import <nixpkgs> {}; runCommand "foo" {} "
        mkdir -p $out
        cp ${pkgs.coreutils}/bin/id /tmp/id
        chmod 2755 /tmp/id
      ")'
      """.strip())

      machine.succeed('[[ $(stat -c %a /tmp/id) = 555 ]]')

      machine.succeed("rm /tmp/id")

      # The checks should also work on 32-bit binaries.
      # First make sure that the 32-bit chmod works at all.
      machine.succeed(r"""
      nix-build --no-sandbox -E '(with import <nixpkgs> {}; runCommand "foo" {} "
        mkdir -p $out
        cp ${pkgs.coreutils}/bin/id /tmp/id
        ${busybox32} chmod 0666 /tmp/id
      ")'
      """.strip())

      machine.succeed('[[ $(stat -c %a /tmp/id) = 666 ]]')

      machine.succeed("rm /tmp/id")

      machine.fail(r"""
      nix-build --no-sandbox -E '(with import <nixpkgs> {}; runCommand "foo" {} "
        mkdir -p $out
        cp ${pkgs.coreutils}/bin/id /tmp/id
        ${busybox32} chmod 2755 /tmp/id
      ")'
      """.strip())

      machine.succeed('[[ $(stat -c %a /tmp/id) = 555 ]]')

      machine.succeed("rm /tmp/id")

      # The tests above use fchmodat(). Test chmod() as well.
      machine.succeed(r"""
      nix-build --no-sandbox -E '(with import <nixpkgs> {}; runCommand "foo" { buildInputs = [ perl ]; } "
        mkdir -p $out
        cp ${pkgs.coreutils}/bin/id /tmp/id
        perl -e \"chmod 0666, qw(/tmp/id) or die\"
      ")'
      """.strip())

      machine.succeed('[[ $(stat -c %a /tmp/id) = 666 ]]')

      machine.succeed("rm /tmp/id")

      machine.fail(r"""
      nix-build --no-sandbox -E '(with import <nixpkgs> {}; runCommand "foo" { buildInputs = [ perl ]; } "
        mkdir -p $out
        cp ${pkgs.coreutils}/bin/id /tmp/id
        perl -e \"chmod 04755, qw(/tmp/id) or die\"
      ")'
      """.strip())

      machine.succeed('[[ $(stat -c %a /tmp/id) = 555 ]]')

      machine.succeed("rm /tmp/id")

      # And test fchmod().
      machine.succeed(r"""
      nix-build --no-sandbox -E '(with import <nixpkgs> {}; runCommand "foo" { buildInputs = [ perl ]; } "
        mkdir -p $out
        cp ${pkgs.coreutils}/bin/id /tmp/id
        perl -e \"my \\\$x; open \\\$x, qw(/tmp/id); chmod 01750, \\\$x or die\"
      ")'
      """.strip())

      machine.succeed('[[ $(stat -c %a /tmp/id) = 1750 ]]')

      machine.succeed("rm /tmp/id")

      machine.fail(r"""
      nix-build --no-sandbox -E '(with import <nixpkgs> {}; runCommand "foo" { buildInputs = [ perl ]; } "
        mkdir -p $out
        cp ${pkgs.coreutils}/bin/id /tmp/id
        perl -e \"my \\\$x; open \\\$x, qw(/tmp/id); chmod 04777, \\\$x or die\"
      ")'
      """.strip())

      machine.succeed('[[ $(stat -c %a /tmp/id) = 555 ]]')

      machine.succeed("rm /tmp/id")
    '';
}
