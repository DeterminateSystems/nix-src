{
  name,
  secret,
  uidRange ? false,
}:

with import <nixpkgs> { };

runCommand name
  {
    requiredSystemFeatures = if uidRange then [ "uid-range" ] else [ ];
  }
  ''
    ls -ln ${secret}
    stat -c '%G' ${secret} > $out
    cat ${secret} >> $out
  ''
