#!/usr/bin/env bash

source common.sh

createFlake1

cat > "$flake1Dir/flake.nix" <<EOF
{
  description = "Bla bla";

  outputs = { self }: {

    packages.$system.hello = derivation {
      name = "hello";
      meta.description = "An implementation of the Hello World program";
    };

    packages.$system.foo = derivation {
      name = "foo";
      meta.description = "A foo package";
    };

    packages.other-system.bar = derivation {
      name = "bar";
      meta.description = "A bar package";
    };

    legacyPackages.$system = {
      xyzzy = derivation {
        name = "xyzzy";
        meta.description = "A xyzzy package";
      };

      # Nested package sets are only searched if they have
      # recurseForDerivations.
      nested = {
        recurseForDerivations = true;
        plugh = derivation {
          name = "plugh-1.2";
          meta.description = "A plugh package";
        };
      };

      hidden = {
        thud = derivation {
          name = "thud";
          meta.description = "A thud package";
        };
      };

      # Evaluation errors in legacyPackages are ignored.
      broken = throw "this package is broken";
    };

    otherSchema.$system.aap = derivation {
      name = "aap";
      meta.description = "An aap package";
    };

  };
}
EOF

expectStderr 0 nix search flake1 ^ | grepQuiet "Found 4 matching packages out of 4."
expectStderr 0 nix search flake1 ^ | grepQuiet "legacyPackages.$system.xyzzy"
[[ $(nix search --json flake1 plugh | jq -c ".\"legacyPackages.$system.nested.plugh\"") = '{"description":"A plugh package","pname":"plugh","version":"1.2"}' ]]
(( $(nix search --json flake1 thud | jq length) == 0 ))
expectStderr 0 nix search flake1#foo ^ | grepQuiet "Found 1 matching packages out of 1."
expectStderr 1 nix search flake1#bar ^
expectStderr 0 nix search flake1#packages.other-system ^ | grepQuiet "packages.other-system.bar"
# Outputs without a schema cannot be searched.
expectStderr 1 nix search "flake1#otherSchema.$system" ^ | grepQuiet "does not have a schema"

# Search walks the inventory of custom schemas, which can return things other than derivations.
schemaFlakeDir=$TEST_ROOT/schema-flake
mkdir -p "$schemaFlakeDir"
cat > "$schemaFlakeDir/flake.nix" <<EOF
{
  outputs = { self }: {
    schemas.things = {
      version = 1;
      doc = "Some things.";
      roles.nix-search = { };
      inventory = output: {
        children = builtins.mapAttrs (name: thing: {
          what = "thing";
          shortDescription = thing.description;
        }) output;
      };
    };

    things.widget.description = "A useful widget";
    things.gadget-2.description = "A useful gadget";
  };
}
EOF

[[ $(nix search --json "path:$schemaFlakeDir" useful | jq -c 'keys') = '["things.gadget-2","things.widget"]' ]]
[[ $(nix search --json "path:$schemaFlakeDir" gadget | jq -c '."things.gadget-2"') = '{"description":"A useful gadget","pname":"gadget-2","version":""}' ]]
