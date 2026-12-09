# Nix's systemd units start a `nix-worker@.service` instance for every
# connection to `nix-worker.socket`, but the nixpkgs NixOS module only
# configures `nix-daemon.socket` and `nix-daemon.service`, which Nix no
# longer ships. Disable those and apply their settings to the instances.
#
# FIXME: remove this once the NixOS module supports `nix-worker@.service`.
{ config, lib, ... }:

let
  cfg = config.systemd.services.nix-daemon;
  unprivileged = config.nix.daemonUser != "root";
in
{
  options.testing.nixWorkerUnits = lib.mkOption {
    type = lib.types.bool;
    default = true;
    description = ''
      Whether to use `nix-worker.socket` rather than `nix-daemon.socket`.
      Disable this for Nix packages that don't have it.
    '';
  };

  config = lib.mkIf config.testing.nixWorkerUnits {
    systemd.sockets.nix-worker.wantedBy = [ "sockets.target" ];

    systemd.services."nix-worker@" = {
      inherit (cfg) path;
      # The NixOS module computes `PATH` from `path`.
      environment = lib.filterAttrs (n: _: n != "PATH") cfg.environment;
      serviceConfig = lib.mkMerge [
        (lib.filterAttrs (
          n: _:
          lib.elem n [
            "CPUSchedulingPolicy"
            "IOSchedulingClass"
            "IOSchedulingPriority"
            "User"
            "Group"
          ]
        ) cfg.serviceConfig)
        (lib.mkIf unprivileged {
          ExecStart = [
            ""
            "${config.nix.package}/libexec/nix-nswrapper ${toString config.nix.settings.start-id} ${toString config.nix.settings.id-count} ${config.nix.package}/bin/nix daemon --for-socket-activation"
          ];
        })
      ];
      # Don't restart running connections when the configuration changes.
      restartIfChanged = false;
    };

    systemd.sockets.nix-daemon.enable = false;
    systemd.services.nix-daemon.enable = false;

    # The NixOS module starts the roots daemon together with
    # `nix-daemon.service`.
    systemd.sockets.nix-roots-daemon.wantedBy = lib.mkIf unprivileged [ "sockets.target" ];
  };
}
