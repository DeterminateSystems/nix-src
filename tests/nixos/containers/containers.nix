# Test whether we can run a NixOS container inside a Nix build using systemd-nspawn.
{ lib, nixpkgs, ... }:

{
  name = "containers";

  nodes = {
    host =
      {
        config,
        lib,
        pkgs,
        nodes,
        ...
      }:
      {
        virtualisation.writableStore = true;
        virtualisation.diskSize = 2048;
        virtualisation.additionalPaths = [
          pkgs.stdenvNoCC
          (import ./systemd-nspawn.nix { inherit nixpkgs; }).toplevel
        ];
        virtualisation.memorySize = 4096;
        nix.settings.substituters = lib.mkForce [ ];
        nix.extraOptions = ''
          extra-experimental-features = auto-allocate-uids cgroups
          extra-system-features = uid-range
        '';
        nix.nixPath = [ "nixpkgs=${nixpkgs}" ];
      };
  };

  testScript =
    { nodes }:
    ''
      start_all()

      host.succeed("nix --version >&2")

      # Test that 'id' gives the expected result in various configurations.

      # Existing UIDs, sandbox.
      host.succeed("nix build --no-auto-allocate-uids --sandbox -L --offline --impure --file ${./id-test.nix} --argstr name id-test-1")
      host.succeed("[[ $(cat ./result) = 'uid=1000(nixbld) gid=100(nixbld) groups=100(nixbld)' ]]")

      # Existing UIDs, no sandbox.
      host.succeed("nix build --no-auto-allocate-uids --no-sandbox -L --offline --impure --file ${./id-test.nix} --argstr name id-test-2")
      host.succeed("[[ $(cat ./result) = 'uid=30001(nixbld1) gid=30000(nixbld) groups=30000(nixbld)' ]]")

      # Auto-allocated UIDs, sandbox.
      host.succeed("nix build --auto-allocate-uids --sandbox -L --offline --impure --file ${./id-test.nix} --argstr name id-test-3")
      host.succeed("[[ $(cat ./result) = 'uid=1000(nixbld) gid=100(nixbld) groups=100(nixbld),65536(build-users)' ]]")

      # Auto-allocated UIDs, no sandbox.
      host.succeed("nix build --auto-allocate-uids --no-sandbox -L --offline --impure --file ${./id-test.nix} --argstr name id-test-4")
      host.succeed("[[ $(cat ./result) = 'uid=872415232 gid=30000(nixbld) groups=30000(nixbld)' ]]")

      # Auto-allocated UIDs, UID range, sandbox.
      host.succeed("nix build --auto-allocate-uids --sandbox -L --offline --impure --file ${./id-test.nix} --argstr name id-test-5 --arg uidRange true")
      host.succeed("[[ $(cat ./result) = 'uid=0(root) gid=0(root) groups=0(root),65536(build-users)' ]]")

      # Auto-allocated UIDs, UID range, no sandbox.
      host.fail("nix build --auto-allocate-uids --no-sandbox -L --offline --impure --file ${./id-test.nix} --argstr name id-test-6 --arg uidRange true")

      # Test that files owned by the build users group in
      # `extra-sandbox-paths` are accessible to the build
      # (https://github.com/NixOS/nix/issues/9276).
      host.succeed("echo secret > /run/nixbld-secret && chown root:nixbld /run/nixbld-secret && chmod 0640 /run/nixbld-secret")

      # Existing UIDs.
      host.succeed("nix build --no-auto-allocate-uids --sandbox --option extra-sandbox-paths /run/nixbld-secret -L --offline --impure --file ${./secret-test.nix} --argstr name secret-test-1 --argstr secret /run/nixbld-secret")
      host.succeed("[[ $(cat ./result) = $'nixbld\\nsecret' ]]")

      # Auto-allocated UIDs.
      host.succeed("nix build --auto-allocate-uids --sandbox --option extra-sandbox-paths /run/nixbld-secret -L --offline --impure --file ${./secret-test.nix} --argstr name secret-test-2 --argstr secret /run/nixbld-secret")
      host.succeed("[[ $(cat ./result) = $'build-users\\nsecret' ]]")

      # Auto-allocated UIDs, UID range.
      host.succeed("nix build --auto-allocate-uids --sandbox --option extra-sandbox-paths /run/nixbld-secret -L --offline --impure --file ${./secret-test.nix} --argstr name secret-test-3 --argstr secret /run/nixbld-secret --arg uidRange true")
      host.succeed("[[ $(cat ./result) = $'build-users\\nsecret' ]]")

      # Run systemd-nspawn in a Nix build.
      host.succeed("nix build --auto-allocate-uids --sandbox -L --offline --impure --file ${./systemd-nspawn.nix} --argstr nixpkgs ${nixpkgs}")
      host.succeed("[[ $(cat ./result/msg) = 'Hello World' ]]")
    '';

}
