# Test cgroups with a single daemon that listens on the socket and starts
# a worker for every connection (as opposed to systemd starting a
# daemon for every connection), and switching from that to
# `nix-worker.socket`.
{ nixpkgs, ... }:

{
  name = "cgroups-forking";

  nodes = {
    host =
      {
        config,
        lib,
        pkgs,
        ...
      }:
      {
        virtualisation.additionalPaths = [ pkgs.stdenvNoCC ];
        nix.extraOptions = ''
          extra-experimental-features = auto-allocate-uids cgroups
          extra-system-features = uid-range
        '';
        nix.settings.use-cgroups = true;
        nix.settings.substituters = lib.mkForce [ ];
        nix.nixPath = [ "nixpkgs=${nixpkgs}" ];

        testing.nixWorkerUnits = lib.mkDefault false;

        # Nix no longer ships units for this kind of daemon.
        systemd.sockets.nix-daemon.listenStreams = lib.mkIf (!config.testing.nixWorkerUnits) [
          "/nix/var/nix/daemon-socket/socket"
        ];
        systemd.services.nix-daemon.serviceConfig = lib.mkIf (!config.testing.nixWorkerUnits) {
          ExecStart = "@${config.nix.package}/bin/nix nix daemon";
          KillMode = "process";
          Delegate = "";
        };

        specialisation.nix-worker.configuration = {
          testing.nixWorkerUnits = true;
        };
      };
  };

  testScript =
    { nodes }:
    ''
      start_all()

      host.wait_for_unit("multi-user.target")

      # Start build in background
      host.execute("NIX_REMOTE=daemon nix build --auto-allocate-uids --file ${./hang.nix} >&2 &")
      service = "/sys/fs/cgroup/system.slice/nix-daemon.service"

      # Wait for cgroups to be created
      host.succeed(f"until [ -e {service}/nix-daemon ]; do sleep 1; done", timeout=30)
      host.succeed(f"until [ -e {service}/nix-build@* ]; do sleep 1; done", timeout=30)

      # Check that there aren't processes where there shouldn't be, and that there are where there should be
      host.succeed(f'[ -z "$(cat {service}/cgroup.procs)" ]')
      host.succeed(f'[ -n "$(cat {service}/nix-daemon/cgroup.procs)" ]')
      host.succeed(f'[ -n "$(cat {service}/nix-build@*/cgroup.procs)" ]')

      # Check controllers.
      host.succeed(f'[ -n "$(cat {service}/cgroup.subtree_control)" ]')
      host.succeed(f'[ -n "$(cat {service}/nix-build@*/memory.peak)" ]')

      with subtest("switching to nix-worker.socket while clients connect"):
          host.succeed("systemctl is-active nix-daemon.socket")
          host.fail("systemctl is-active nix-worker.socket")
          # Connections during the switch must not leave the socket in a
          # state where it no longer serves connections. (Connections
          # between stopping the old socket and starting the new one are
          # refused, so ignore errors.)
          host.succeed("(while true; do timeout 10 nix store info --store daemon || true; done) > /dev/null 2>&1 & echo $! > /tmp/clients.pid")
          host.succeed("/run/current-system/specialisation/nix-worker/bin/switch-to-configuration test")
          host.succeed("kill $(cat /tmp/clients.pid)")
          host.fail("systemctl is-active nix-daemon.socket")
          host.succeed("systemctl is-active nix-worker.socket")
          host.succeed("timeout 10 nix store info --store daemon")
          host.wait_until_succeeds("journalctl -u 'nix-worker@*' | grep -q 'accepted connection'", timeout=30)
          # The build of the old daemon keeps running.
          host.succeed(f'[ -n "$(cat {service}/nix-build@*/cgroup.procs)" ]')
    '';

}
