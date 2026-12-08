let
  inherit (import ../config.nix) mkDerivation;
in
mkDerivation {
  name = "invalid-utf8";
  buildCommand = ''
    # A truncated UTF-8 sequence, which ends up in the error message
    # of the build result.
    printf '\xe2d\n'
    exit 1
  '';
}
