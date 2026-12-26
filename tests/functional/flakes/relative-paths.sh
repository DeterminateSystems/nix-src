#!/usr/bin/env bash

source ./common.sh

requireGit

rootFlake="$TEST_ROOT/flake1"
subflake0="$rootFlake/sub0"
subflake1="$rootFlake/sub1"
subflake2="$rootFlake/sub2"

mkdir -p "$rootFlake" "$subflake0" "$subflake1" "$subflake2"

cat > "$rootFlake/flake.nix" <<EOF
{
  inputs.sub0.url = ./sub0;
  outputs = { self, sub0 }: {
    x = 2;
    y = self.x * sub0.x;
  };
}
EOF

cat > "$subflake0/flake.nix" <<EOF
{
  outputs = { self }: {
    x = 7;
  };
}
EOF

[[ $(nix eval "$rootFlake#x") = 2 ]]
[[ $(nix eval "$rootFlake#y") = 14 ]]

cat > "$subflake1/flake.nix" <<EOF
{
  inputs.root.url = "../";
  outputs = { self, root }: {
    x = 3;
    y = self.x * root.x;
  };
}
EOF

[[ $(nix eval "$rootFlake?dir=sub1#y") = 6 ]]

initGitRepo "$rootFlake"
git -C "$rootFlake" add flake.nix sub0/flake.nix sub1/flake.nix

[[ $(nix eval "$subflake1#y") = 6 ]]

cat > "$subflake2/flake.nix" <<EOF
{
  inputs.root.url = ./..;
  inputs.sub1.url = "../sub1";
  outputs = { self, root, sub1 }: {
    x = 5;
    y = self.x * sub1.x;
  };
}
EOF

git -C "$rootFlake" add flake.nix sub2/flake.nix

[[ $(nix eval "$subflake2#y") = 15 ]]

# Make sure that this still works after committing the lock file.
git -C "$rootFlake" add sub2/flake.lock
[[ $(nix eval "$subflake2#y") = 15 ]]

# Relative path inputs must not make prefetch-inputs fail.
nix flake prefetch-inputs "$subflake2"

[[ $(jq --indent 0 --compact-output . < "$subflake2/flake.lock") =~ ^'{"nodes":{"root":{"inputs":{"root":"root_2","sub1":"sub1"}},"root_2":{"inputs":{"sub0":"sub0"},"locked":{"path":"..","type":"path"},"original":{"path":"..","type":"path"},"parent":[]},"root_3":{"inputs":{"sub0":"sub0_2"},"locked":{"path":"../","type":"path"},"original":{"path":"../","type":"path"},"parent":["sub1"]},"sub0":{"locked":{"path":"sub0","type":"path"},"original":{"path":"sub0","type":"path"},"parent":["root"]},"sub0_2":{"locked":{"path":"sub0","type":"path"},"original":{"path":"sub0","type":"path"},"parent":["sub1","root"]},"sub1":{"inputs":{"root":"root_3"},"locked":{"path":"../sub1","type":"path"},"original":{"path":"../sub1","type":"path"},"parent":[]}},"root":"root","version":7}'$ ]]

# Make sure there are no content locks for relative path flakes.
(! grep "$TEST_ROOT" "$subflake2/flake.lock")
if ! isTestOnNixOS; then
    (! grep "$NIX_STORE_DIR" "$subflake2/flake.lock")
fi
(! grep narHash "$subflake2/flake.lock")

# Test `nix flake archive` with relative path flakes.
git -C "$rootFlake" add flake.lock
git -C "$rootFlake" commit -a -m Foo

json=$(nix flake archive --json "$rootFlake" --to "$TEST_ROOT/store2")
[[ $(echo "$json" | jq .inputs.sub0.inputs) = {} ]]
[[ -n $(echo "$json" | jq .path) ]]

nix flake prefetch --out-link "$TEST_ROOT/result" "$rootFlake"
outPath=$(readlink "$TEST_ROOT/result")

[ -e "$TEST_ROOT/store2/nix/store/$(basename "$outPath")" ]

# Test circular relative path flakes. FIXME: doesn't work at the moment.
if false; then

cat > "$rootFlake/flake.nix" <<EOF
{
  inputs.sub1.url = "./sub1";
  inputs.sub2.url = "./sub1";
  outputs = { self, sub1, sub2 }: {
    x = 2;
    y = self.x * sub1.x * sub2.x;
    z = sub1.y * sub2.y;
  };
}
EOF

[[ $(nix eval "$rootFlake#x") = 30 ]]
[[ $(nix eval "$rootFlake#z") = 90 ]]

fi

# https://github.com/NixOS/nix/pull/10089#discussion_r2041984987
# https://github.com/NixOS/nix/issues/13018
mkdir -p "$TEST_ROOT/issue-13018/example"
(
  cd "$TEST_ROOT/issue-13018"
  git init
  echo '{ outputs = _: { }; }' >flake.nix
  cat >example/flake.nix <<EOF
{
  inputs.parent.url = ../.;
  outputs = { parent, ... }: builtins.seq parent { ok = null; };
}
EOF
  git add -N .
  cd example
  # Important: the error does not trigger for an in-memory lock!
  nix flake lock
  # would fail:
  nix eval .#ok
)

# https://github.com/NixOS/nix/issues/13164
mkdir -p "$TEST_ROOT/issue-13164/nested-flake1/nested-flake2"
(
  initGitRepo "$TEST_ROOT/issue-13164"
  cd "$TEST_ROOT/issue-13164"
  cat >flake.nix <<EOF
{
  inputs.nestedFlake1.url = "path:./nested-flake1";
  outputs = { self, nestedFlake1 }: {
    inherit nestedFlake1;
  };
}
EOF

  cat >nested-flake1/flake.nix <<EOF
{
  inputs.nestedFlake2.url = "path:./nested-flake2";

  outputs = { self, nestedFlake2 }: {
    name = "nestedFlake1";
    inherit nestedFlake2;
  };
}
EOF

  cat >nested-flake1/nested-flake2/flake.nix <<EOF
{
  outputs = { self }: {
    name = "nestedFlake2";
  };
}
EOF

  git add .
  git commit -m "Initial commit"

  # I don't understand why two calls are necessary to reproduce the issue.
  nix eval --json .#nestedFlake1.nestedFlake2 --no-eval-cache
  nix eval --json .#nestedFlake1.nestedFlake2 --no-eval-cache
)

# A flake input is some location defined by the input plus a subdir (where
# `flake.nix` should be in that location). Subdir composes uniformly across
# schemes: `github:foo/bar?dir=x`, `path:/abs?dir=x`, and `path:./rel?dir=x`
# all locate the flake at `<exposed-source>/x/flake.nix`. So the flake for
# `path:./sub?dir=inner` lives at `<parent>/sub/inner`, despite the quirk
# described in https://github.com/NixOS/nix/issues/16214
mkdir -p "$TEST_ROOT/reldir/sub/inner" "$TEST_ROOT/reldir/alt/deep"
(
  initGitRepo "$TEST_ROOT/reldir"
  cd "$TEST_ROOT/reldir"
  cat >sub/inner/flake.nix <<EOF
{
  outputs = { ... }: { tag = "correct"; };
}
EOF
  cat >flake.nix <<EOF
{
  inputs.sub.url = "path:./sub?dir=inner";
  outputs = { sub, ... }: { tag = sub.tag; };
}
EOF
  git add flake.nix sub/inner/flake.nix
  nix flake lock
  [[ $(nix eval --raw .#tag) = "correct" ]]

  # The subdir must also compose when the input is replaced via
  # --override-input by a ref that itself carries a `?dir=` subdir. This
  # exercises the `hasOverride` branch of call-flake.nix, where the subdir
  # comes from the override's `dir` attribute rather than the lock file.
  # We can't produce a relative path through the CLI yet, so we only test the
  # `--override-input` with an absolute path here.
  cat >alt/deep/flake.nix <<EOF
{
  outputs = { ... }: { tag = "overridden"; };
}
EOF
  git add alt/deep/flake.nix
  [[ $(nix eval --raw --override-input sub "path:$TEST_ROOT/reldir/alt?dir=deep" .#tag) = "overridden" ]]
)

# Relative subflakes that don't have inputs that need locking don't
# need a lock file of their own. Otherwise, version 8 lock files
# require one, while version 7 lock files lock the inputs of relative
# subflakes in the lock file of the referring flake.
for lockFileFormat in 7 8; do
(
  export NIX_CONFIG="${NIX_CONFIG:-}
extra-experimental-features = lock-file-v8
lock-file-format = $lockFileFormat"

  rootFlake="$TEST_ROOT/relsub-v$lockFileFormat"
  depFlake="$TEST_ROOT/relsub-dep"

  rm -rf "$rootFlake"
  mkdir -p "$rootFlake/sub" "$rootFlake/sub2/inner" "$rootFlake/sub3" "$rootFlake/only3" "$depFlake"

  initGitRepo "$rootFlake"

  cat > "$depFlake/flake.nix" <<EOF
{
  outputs = { self }: { x = 5; };
}
EOF

  # A subflake without inputs.
  cat > "$rootFlake/sub/flake.nix" <<EOF
{
  outputs = { self }: { x = 2; };
}
EOF

  # Same, but referenced with a subdirectory.
  cat > "$rootFlake/sub2/inner/flake.nix" <<EOF
{
  outputs = { self }: { x = 3; };
}
EOF

  # A subflake whose only input is another relative subflake.
  cat > "$rootFlake/sub3/flake.nix" <<EOF
{
  inputs.sub.url = "path:../sub";
  outputs = { self, sub }: { x = sub.x * 7; };
}
EOF

  cat > "$rootFlake/flake.nix" <<EOF
{
  inputs.sub.url = "path:./sub";
  inputs.sub2.url = "path:./sub2?dir=inner";
  inputs.sub3.url = "path:./sub3";
  outputs = { self, sub, sub2, sub3 }: { x = sub.x * sub2.x * sub3.x; };
}
EOF

  # A flake that only reaches 'sub' via 'sub3'.
  cat > "$rootFlake/only3/flake.nix" <<EOF
{
  inputs.sub3.url = "path:../sub3";
  outputs = { self, sub3 }: { x = sub3.x; };
}
EOF

  git -C "$rootFlake" add .

  nix flake lock "$rootFlake"
  [[ $(nix eval "$rootFlake#x") = 84 ]]
  [[ $(nix eval "$rootFlake/only3#x") = 14 ]]
  [[ ! -e "$rootFlake/sub/flake.lock" ]]
  [[ ! -e "$rootFlake/sub2/inner/flake.lock" ]]
  [[ ! -e "$rootFlake/sub3/flake.lock" ]]

  # Give 'sub' an input that needs locking.
  cat > "$rootFlake/sub/flake.nix" <<EOF
{
  inputs.dep.url = "path:$depFlake";
  outputs = { self, dep }: { x = dep.x; };
}
EOF

  if [[ $lockFileFormat = 8 ]]; then
    # 'sub' now requires a lock file. This is checked when locking...
    expectStderr 1 nix flake lock "$rootFlake" \
      | grepQuiet "relative path input 'sub' does not have a lock file"

    # ...and at evaluation time, since 'only3' only reaches 'sub' via
    # 'sub3', which doesn't need a lock file.
    nix flake lock "$rootFlake/only3"
    [[ ! -e "$rootFlake/only3/flake.lock" ]]
    expectStderr 1 nix eval "$rootFlake/only3#x" \
      | grepQuiet "relative path input 'sub' does not have a lock file"

    nix flake lock "$rootFlake/sub"
    [[ -e "$rootFlake/sub/flake.lock" ]]
  else
    # Version 7 lock files record relative subflakes in the lock file
    # of the referring flake, so a change to their inputs requires an
    # update of that lock file.
    expectStderr 1 nix eval "$rootFlake#x" \
      | grepQuiet "called without required argument 'dep'"
    nix flake update --flake "$rootFlake"
    nix flake update --flake "$rootFlake/only3"
    [[ $(jq -r .nodes.dep.locked.type "$rootFlake/flake.lock") = path ]]
    [[ $(jq -r .nodes.dep.locked.type "$rootFlake/only3/flake.lock") = path ]]
    [[ ! -e "$rootFlake/sub/flake.lock" ]]
  fi

  git -C "$rootFlake" add .
  nix flake lock "$rootFlake"
  [[ $(nix eval "$rootFlake#x") = 525 ]]
  [[ $(nix eval "$rootFlake/only3#x") = 35 ]]
)
done

# A version 8 flake uses the version 7 lock files of its dependencies
# as is, so invalid 'parent' attributes in those must be reported
# rather than crash or loop.
(
  v8Flags=(--extra-experimental-features lock-file-v8 --lock-file-format 8)

  depFlake="$TEST_ROOT/badparent-dep"
  topFlake="$TEST_ROOT/badparent-top"

  rm -rf "$depFlake" "$topFlake"
  mkdir -p "$depFlake/sub" "$topFlake"

  cat > "$depFlake/sub/flake.nix" <<EOF
{
  outputs = { self }: { x = 3; };
}
EOF

  cat > "$depFlake/flake.nix" <<EOF
{
  inputs.sub.url = "path:./sub";
  outputs = { self, sub }: { x = sub.x * 2; };
}
EOF

  cat > "$topFlake/flake.nix" <<EOF
{
  inputs.dep.url = "path:$depFlake";
  outputs = { self, dep }: { x = dep.x; };
}
EOF

  nix flake lock --lock-file-format 7 "$depFlake"
  [[ $(jq -c .nodes.sub.parent "$depFlake/flake.lock") = '[]' ]]
  [[ $(nix eval "${v8Flags[@]}" "$topFlake#x") = 6 ]]
  [[ $(jq .version "$topFlake/flake.lock") = 8 ]]

  jq 'del(.nodes.sub.parent)' "$depFlake/flake.lock" > "$TEST_ROOT/flake.lock.tmp"
  mv "$TEST_ROOT/flake.lock.tmp" "$depFlake/flake.lock"
  nix flake update "${v8Flags[@]}" dep --flake "$topFlake"
  expectStderr 1 nix eval "${v8Flags[@]}" "$topFlake#x" \
    | grepQuiet "relative path input 'sub' lacks a 'parent' attribute in the lock file"

  jq '.nodes.sub.parent = ["sub"]' "$depFlake/flake.lock" > "$TEST_ROOT/flake.lock.tmp"
  mv "$TEST_ROOT/flake.lock.tmp" "$depFlake/flake.lock"
  nix flake update "${v8Flags[@]}" dep --flake "$topFlake"
  expectStderr 1 nix eval "${v8Flags[@]}" "$topFlake#x" \
    | grepQuiet "the 'parent' attributes of relative path input 'sub' in the lock file form a cycle"
)
