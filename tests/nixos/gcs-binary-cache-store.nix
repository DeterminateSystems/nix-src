{ config, ... }:

let
  pkgs = config.nodes.machine.nixpkgs.pkgs;

  pkgA = pkgs.writeText "gcs-test-pkg-a" "hello from gcs";

  # Fetched concurrently in the token refresh test.
  extraPaths = map (i: pkgs.writeText "gcs-test-extra-${toString i}" "extra ${toString i}") (
    pkgs.lib.range 1 8
  );

  token = "test-access-token";
  port = 4443;

  # authorized_user ADC file pointing at the mock's /token endpoint.
  # So we can do the full refresh-token flow runs without needing RS256 signing.
  adcFile = pkgs.writeText "adc.json" (
    builtins.toJSON {
      type = "authorized_user";
      client_id = "dummy";
      client_secret = "dummy";
      refresh_token = "dummy";
      token_uri = "http://localhost:${toString port}/token";
    }
  );

  # external_account (workload identity federation):
  # This mock's STS endpoint.
  # The second variant additionally impersonates a service account.
  subjectTokenFile = pkgs.writeText "subject-token" "fake-oidc-subject-token";
  externalAccount = {
    type = "external_account";
    audience = "//iam.googleapis.com/projects/0/locations/global/workloadIdentityPools/p/providers/x";
    subject_token_type = "urn:ietf:params:oauth:token-type:jwt";
    token_url = "http://localhost:${toString port}/sts";
    credential_source.file = "${subjectTokenFile}";
  };
  wifAdc = pkgs.writeText "wif-adc.json" (builtins.toJSON externalAccount);
  wifImpersonateAdc = pkgs.writeText "wif-imp-adc.json" (
    builtins.toJSON (
      externalAccount
      // {
        service_account_impersonation_url = "http://localhost:${toString port}/v1/projects/-/serviceAccounts/sa@example.iam.gserviceaccount.com:generateAccessToken";
      }
    )
  );
in
{
  name = "gcs-binary-cache-store";

  nodes.machine =
    { pkgs, ... }:
    {
      virtualisation.writableStore = true;
      virtualisation.additionalPaths = [ pkgA ] ++ extraPaths;
      environment.systemPackages = [ pkgs.curl ];
      nix.extraOptions = ''
        experimental-features = nix-command
        substituters =
      '';
      systemd.services.gcs-mock = {
        wantedBy = [ "multi-user.target" ];
        serviceConfig.ExecStart = "${pkgs.python3}/bin/python3 ${./gcs-mock-server.py} --port ${toString port} --token ${token} --public-bucket public-cache --denied-bucket denied-cache";
      };
      # gs:// URLs always target storage.googleapis.com; redirect them to the mock.
      # Test commands get this via /etc/profile, the daemon (for builtin:fetchurl)
      # via its unit.
      environment.variables._NIX_TEST_GCS_ENDPOINT = "http://localhost:${toString port}";
      systemd.services.nix-daemon.environment = {
        GOOGLE_APPLICATION_CREDENTIALS = "${adcFile}";
        _NIX_TEST_GCS_ENDPOINT = "http://localhost:${toString port}";
      };
    };

  testScript =
    { nodes }:
    # python
    ''
      import json

      PKG_A = "${pkgA}"
      ENV = "GOOGLE_APPLICATION_CREDENTIALS=${adcFile}"

      def store_url(bucket, **extra):
          q = "&".join(f"{k}={v}" for k, v in extra.items())
          return f"gs://{bucket}?{q}" if q else f"gs://{bucket}"

      machine.wait_for_unit("gcs-mock.service")
      machine.wait_for_open_port(${toString port})

      url = store_url("private-cache")

      # === auth is actually enforced (no creds → 401) ===
      out = machine.fail(f"nix store info --store '{url}' 2>&1")
      assert "401" in out, out

      # === push/pull round-trip with ADC auth ===
      machine.succeed(f"{ENV} nix copy --to '{url}' {PKG_A}")
      machine.succeed(f"nix store delete --ignore-liveness {PKG_A}")
      machine.fail(f"nix path-info {PKG_A}")
      machine.succeed(f"{ENV} nix copy --no-check-sigs --from '{url}' {PKG_A}")
      machine.succeed(f"nix path-info {PKG_A}")

      # === workload identity federation (external_account) ===
      # Direct STS token exchange: file subject-token source, no impersonation.
      WIF = "GOOGLE_APPLICATION_CREDENTIALS=${wifAdc}"
      machine.succeed(f"{WIF} nix copy --to '{url}' {PKG_A}")
      machine.succeed(f"nix store delete --ignore-liveness {PKG_A}")
      machine.succeed(f"{WIF} nix copy --no-check-sigs --from '{url}' {PKG_A}")
      machine.succeed(f"nix path-info {PKG_A}")

      # Federated token exchanged again for an impersonated service-account token.
      WIF_IMP = "GOOGLE_APPLICATION_CREDENTIALS=${wifImpersonateAdc}"
      machine.succeed(f"nix store delete --ignore-liveness {PKG_A}")
      machine.succeed(f"{WIF_IMP} nix copy --no-check-sigs --from '{url}' {PKG_A}")
      machine.succeed(f"nix path-info {PKG_A}")

      # === direct gs:// downloads use ADC too ===
      info_url = "gs://private-cache/nix-cache-info"
      out = machine.fail(f"nix store prefetch-file {info_url} 2>&1")
      assert "401" in out, out
      prefetched = json.loads(machine.succeed(f"{ENV} nix store prefetch-file --json {info_url}"))
      out = machine.succeed(
          f"{ENV} nix eval --impure --raw --expr "
          f"'builtins.readFile (builtins.fetchurl \"{info_url}\")'"
      )
      assert "StoreDir" in out, out
      # builtin:fetchurl in the daemon, which has its own ADC and test endpoint.
      # (root would otherwise use the local store directly and build in-process.)
      machine.succeed(
          "nix build --store daemon --impure --no-link --expr '"
          f'import <nix/fetchurl.nix> {{ name = "gcs-direct"; url = "{info_url}"; hash = "{prefetched["hash"]}"; }}'
          "'"
      )

      # === anonymous read from public bucket ===
      pub = store_url("public-cache")
      machine.succeed(f"{ENV} nix copy --to '{pub}' {PKG_A}")
      machine.succeed(f"nix store delete --ignore-liveness {PKG_A}")
      machine.succeed(f"nix copy --no-check-sigs --from '{pub}' {PKG_A}")
      machine.succeed(f"nix path-info {PKG_A}")

      # === multipart upload through S3CompatBinaryCacheStore ===
      large = machine.succeed(
          "dd if=/dev/urandom of=/tmp/large bs=1M count=10 2>/dev/null && "
          "nix-store --add /tmp/large"
      ).strip()
      mp_url = store_url(
          "private-cache",
          **{"multipart-upload": "true", "multipart-threshold": str(5 * 1024 * 1024)}
      )
      out = machine.succeed(f"{ENV} nix copy --debug --to '{mp_url}' {large} 2>&1")
      assert "using GCS multipart upload" in out, out
      assert "parts uploaded" in out, out
      machine.succeed(f"nix store delete --ignore-liveness {large}")
      machine.succeed(f"{ENV} nix copy --no-check-sigs --from '{mp_url}' {large}")
      machine.succeed(f"nix path-info {large}")

      # === builtin:fetchurl gs:// with a URL-supplied endpoint ===
      # A gs:// URL cannot carry an endpoint. Bearer tokens are host-independent
      # and a URL-supplied one would let a derivation exfiltrate the daemon's token.
      info_url = "gs://private-cache/nix-cache-info?endpoint=http://localhost:${toString port}"
      out = machine.fail(
          f"{ENV} nix build --debug --impure --no-link --expr '"
          f'import <nix/fetchurl.nix> {{ name = "gcs-fork-test"; url = "{info_url}"; sha256 = "{"0"*52}"; }}'
          "' 2>&1"
      )
      assert "not accepted in a gs:// URL" in out, out

      # === user-project header forwarded ===
      up_url = store_url("billing-cache", **{"user-project": "billing-proj"})
      machine.succeed(f"{ENV} nix copy --to '{up_url}' {PKG_A}")
      machine.wait_until_succeeds(
          "journalctl -u gcs-mock --no-pager | grep -q user-project=billing-proj",
          timeout=30,
      )

      # === a 403 is a permission error, not a cache miss ===
      # Unlike S3, GCS returns 404 for missing objects to principals that can read
      # them, so a 403 must not make the cache look empty.
      denied = store_url("denied-cache")
      out = machine.fail(f"{ENV} nix path-info --store '{denied}' {PKG_A} 2>&1")
      assert "HTTP error 403" in out, out
      assert "storage.objects.get" in out, out
      assert "is not valid" not in out, out

      machine.succeed(f"nix store delete --ignore-liveness {PKG_A}")
      out = machine.fail(f"{ENV} nix copy --no-check-sigs --from '{denied}' {PKG_A} 2>&1")
      assert "HTTP error 403" in out, out

      # === concurrent 401s share one token refresh ===
      # The mock rotates its token on the first NAR request, so the NAR
      # downloads, which run concurrently, all get 401 with the token Nix has cached.
      EXTRA = "${pkgs.lib.concatStringsSep " " extraPaths}"
      MOCK = "http://localhost:${toString port}"
      machine.succeed(f"{ENV} nix copy --to '{url}' {EXTRA}")
      machine.succeed(f"nix store delete --ignore-liveness {EXTRA}")

      def token_requests():
          return json.loads(machine.succeed(f"curl -sf {MOCK}/_stats"))["token_requests"]

      machine.succeed(f"curl -sf -X POST {MOCK}/_rotate")
      before = token_requests()
      # A fresh narinfo cache, so the lookups actually reach the mock.
      out = machine.succeed(
          f"{ENV} XDG_CACHE_HOME=$(mktemp -d) nix copy --no-check-sigs --from '{url}' {EXTRA} 2>&1"
      )
      machine.succeed(f"nix path-info {EXTRA}")
      # One for the initial token, one for the shared refresh.
      assert token_requests() - before == 2, (token_requests() - before, out)
      assert "retrying" not in out, out
    '';
}
