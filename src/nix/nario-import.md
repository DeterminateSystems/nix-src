R""(

# Examples

* Import store paths from the file named `dump`:

  ```console
  # nix nario import < dump.nario
  ```

* Import store paths from `dump.nario`, replacing store paths that already exist with different contents, and adding the signatures from `dump.nario` to store paths that already exist:

  ```console
  # nix nario import --repair < dump.nario
  ```

# Description

This command reads from standard input a serialization of store paths produced by `nix nario export` and adds them to the Nix store.

By default, store paths in the nario that are already valid in the Nix store are skipped. With `--repair`, a store path that is already valid is replaced by the one in the nario if their NAR hashes differ. If the NAR hashes are the same, any signatures in the nario that the existing store path lacks are added to it.

)""
