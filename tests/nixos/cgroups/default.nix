# Test cgroups with systemd starting a daemon for every connection
# (`nix-worker@.service`).
{ nixpkgs, ... }:

{
  name = "cgroups";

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
        virtualisation.memorySize = 4096;
        nix.extraOptions = ''
          extra-experimental-features = auto-allocate-uids cgroups
          extra-system-features = uid-range
        '';
        nix.settings.use-cgroups = true;
        nix.settings.substituters = lib.mkForce [ ];
        nix.nixPath = [ "nixpkgs=${nixpkgs}" ];
        environment.systemPackages = [
          pkgs.jq
          pkgs.socat
        ];

        # Like systemd < 254, which doesn't support `DelegateSubgroup=`.
        specialisation.no-delegate-subgroup.configuration = {
          systemd.services."nix-worker@".serviceConfig.DelegateSubgroup = "";
        };
      };
  };

  testScript =
    { nodes }:
    ''
      import os

      start_all()

      host.wait_for_unit("multi-user.target")

      def start_build():
          """Start a build in the background, and return its cgroup and the cgroup of its daemon."""
          host.execute("NIX_REMOTE=daemon nix build --auto-allocate-uids --file ${./hang.nix} >&2 &")
          find = "find /sys/fs/cgroup/system.slice -mindepth 3 -maxdepth 3 -type d -name 'nix-build@*'"
          host.wait_until_succeeds(f"{find} | grep -q .", timeout=60)
          build = host.succeed(find).strip()
          return build, os.path.dirname(build)

      def check_layout(build, service):
          # The daemon's unit has no processes of its own, so it can enable controllers for the build.
          assert "nix-worker@" in service, service
          host.succeed(f"[ -z \"$(cat '{service}/cgroup.procs')\" ]")
          host.succeed(f"[ -n \"$(cat '{service}/supervisor/cgroup.procs')\" ]")
          host.succeed(f"[ -n \"$(cat '{build}/cgroup.procs')\" ]")
          host.succeed(f"grep -w memory '{service}/cgroup.subtree_control'")
          host.succeed(f"[ -n \"$(cat '{build}/memory.peak')\" ]")
          host.succeed(f"[ -e '{build}/io.stat' ]")
          host.succeed(f"grep oom_kill '{build}/memory.events'")

      def stop_build(build, service):
          # Killing the client stops its daemon, which kills the build.
          host.succeed("pkill -f '^nix build'")
          host.wait_until_succeeds(f"! [ -e '{service}' ]", timeout=60)

      with subtest("build cgroups are delegated the controllers"):
          build, service = start_build()
          check_layout(build, service)
          host.succeed(f"nix ps --json | jq -e --arg cgroup '{build}' '.[0].cgroup == $cgroup and .[0].rss != null'")
          host.succeed("nix ps --json | jq -e '.[0].resourceUsage | .memoryPeak > 0 and .ioReadBytes != null and .ioWriteBytes != null and .oomKilledProcessCount == 0'")

      with subtest("restarting the socket doesn't affect running connections"):
          host.succeed("systemctl restart nix-worker.socket")
          host.succeed("nix store info --store daemon")
          host.succeed(f"[ -n \"$(cat '{build}/cgroup.procs')\" ]")

      with subtest("bursts of connections work"):
          # Without `TriggerLimitIntervalSec=0`, more than 200 connections in 2 seconds would make systemd stop accepting connections.
          host.succeed("seq 500 | xargs -P 16 -I '{}' sh -c 'nix store info --store daemon > /dev/null'")
          host.succeed("systemctl is-active nix-worker.socket")

      with subtest("more than 64 concurrent connections work"):
          host.succeed("for i in $(seq 80); do (sleep infinity | socat - UNIX-CONNECT:/nix/var/nix/daemon-socket/socket) > /dev/null 2>&1 & done")
          host.wait_until_succeeds("[ $(systemctl list-units 'nix-worker@*' --state=running --no-legend | wc -l) -ge 80 ]", timeout=60)
          host.succeed("nix store info --store daemon")
          host.succeed("pkill -x socat")

      with subtest("killing the client stops its daemon and build"):
          stop_build(build, service)

      with subtest("nix build --json reports the build's resource usage"):
          host.succeed(
              "NIX_REMOTE=daemon nix build --auto-allocate-uids --no-link --json "
              "--file ${./resource-usage.nix} > /tmp/resource-usage.json"
          )
          host.succeed("cat /tmp/resource-usage.json >&2")
          host.succeed(
              "jq --exit-status '.[0].resourceUsage | "
              "(.memoryPeak > 33554432) and ((.memorySwapPeak // 0) == 0) and (.oomKilledProcessCount == 0)"
              "' /tmp/resource-usage.json"
          )

      with subtest("a crashing daemon leaves a crash report"):
          # Enable Sentry with an endpoint that keeps reports pending.
          host.succeed("echo -n file:///tmp/sentry-endpoint > /etc/nix/sentry-endpoint")
          host.succeed("(sleep infinity | socat - UNIX-CONNECT:/nix/var/nix/daemon-socket/socket) > /dev/null 2>&1 &")
          unit = host.wait_until_succeeds("systemctl list-units 'nix-worker@*' --state=running --no-legend --plain | awk '{print $1}' | grep .", timeout=60).strip()
          # The daemon sets up Sentry before it handles the connection.
          host.wait_until_succeeds(f"journalctl -u '{unit}' | grep -q 'accepted connection'", timeout=60)
          pid = host.succeed(f"systemctl show -p MainPID --value '{unit}'").strip()
          # Not SIGSEGV: after the crash handler, Nix's stack overflow
          # handler gets it, which ignores a SIGSEGV sent with kill().
          host.succeed(f"kill -ABRT {pid}")
          # The crash handler must have written the report before systemd
          # killed it along with the rest of the unit's cgroup.
          host.wait_until_succeeds(f"! systemctl is-active '{unit}'", timeout=60)
          host.succeed("ls /root/.cache/nix/sentry/pending/*.dmp")
          host.succeed("rm /etc/nix/sentry-endpoint")

      with subtest("without DelegateSubgroup, the daemon moves itself into a leaf cgroup"):
          host.succeed("/run/current-system/specialisation/no-delegate-subgroup/bin/switch-to-configuration test")
          build, service = start_build()
          check_layout(build, service)
          stop_build(build, service)
    '';

}
