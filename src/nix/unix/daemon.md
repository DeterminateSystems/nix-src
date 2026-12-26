R""(

# Examples

* Run the daemon:

  ```console
  # nix daemon
  ```

* Run the daemon and listen on standard I/O instead of binding to a UNIX socket:

  ```console
  # nix daemon --stdio
  ```

* Run the daemon and force all connections to be trusted:

  ```console
  # nix daemon --force-trusted
  ```

* Run the daemon and force all connections to be untrusted:

  ```console
  # nix daemon --force-untrusted
  ```

* Run the daemon, listen on standard I/O, and force all connections to use Nix's default trust:

  ```console
  # nix daemon --stdio --default-trust
  ```

# Description

This command runs the Nix daemon, which is a required component in
multi-user Nix installations. It runs build tasks and other
operations on the Nix store on behalf of non-root users. Usually you
don't run the daemon directly; instead it's managed by a service
management framework such as `systemd` on Linux, or `launchctl` on Darwin.

Note that this daemon does not fork into the background.

# Socket path

Unless `--stdio` is used, the daemon listens on a Unix domain socket.
The socket path is determined similarly as for the [Local Daemon Store](@docroot@/store/types/local-daemon-store.md):

1. The `--socket-path` flag, if passed.

2. The [`NIX_DAEMON_SOCKET_PATH`] environment variable, if set.

3. Otherwise, `daemon-socket/socket` within the store's state directory.
   The [Local Store], [Local Daemon Store], and [Experimental SSH Store with filesystem mounted] each have their own per-store state directory.
   For other store types, the global [`NIX_STATE_DIR`] is used.

[`NIX_DAEMON_SOCKET_PATH`]: @docroot@/command-ref/env-common.md#env-NIX_DAEMON_SOCKET_PATH
[`NIX_STATE_DIR`]: @docroot@/command-ref/env-common.md#env-NIX_STATE_DIR
[Local Store]: @docroot@/store/types/local-store.md
[Local Daemon Store]: @docroot@/store/types/local-daemon-store.md
[Experimental SSH Store with filesystem mounted]: @docroot@/store/types/experimental-ssh-store-with-filesystem-mounted.md

# Systemd socket activation

The systemd units in the Nix distribution start a separate daemon for
every client connection. The `nix-worker.socket` unit has
`Accept=yes`, so for each connection systemd starts an instance of
`nix-worker@.service`, which runs `nix daemon --for-socket-activation`.
This daemon authenticates the client in the same way as a daemon
listening on a socket, handles that one connection and then exits.

These units replace `nix-daemon.socket` and `nix-daemon.service`, which
ran a single daemon. Both pairs of units listen on the same socket, so
enable only one of them.

`nix-worker.socket` raises some of systemd's limits for sockets with
`Accept=yes`:

```
[Socket]
MaxConnections=4096
TriggerLimitIntervalSec=0
PollLimitBurst=2000
```

By default, systemd refuses connections beyond 64 concurrent ones,
throttles connections beyond 150 polling events per 2 seconds, and
stops accepting connections altogether after 200 connections in 2
seconds, until the socket unit is restarted.

`nix-worker@.service` has `Delegate=yes` and `DelegateSubgroup=supervisor`,
so each connection gets its own cgroup, delegated to Nix:

```
system-nix\x2dworker.slice/
└── nix-worker@<n>-<pid>-<uid>.service/   no processes; cpu, memory, io and pids controllers enabled
    ├── supervisor/                       the daemon
    └── nix-build@<hash>-<uid>/           one per build (with `use-cgroups`)
```

Since the delegated cgroup contains no processes itself, the daemon can
enable the controllers that give builds statistics such as
`memory.peak`. Without `DelegateSubgroup=` (systemd versions older than
254), the daemon moves itself into `supervisor/`.

Without `--for-socket-activation`, `nix daemon` listens on a socket
itself and starts a worker process for every connection, for use
outside of systemd. It also supports systemd socket activation with
`Accept=no`, including listening on multiple addresses; for example,
the following stanza in a socket unit makes the daemon listen on two
Unix domain sockets:

```
[Socket]
ListenStream=/nix/var/nix/daemon-socket/socket
ListenStream=/nix/var/nix/daemon-socket/socket-2
```

If that socket unit is not named `nix-daemon.socket`, e.g.
`nix-daemon-ci.socket`, you should set the `FileDescriptorName=nix-daemon.socket`
option to help Nix identify the file descriptors that should be
listened on.

)""
