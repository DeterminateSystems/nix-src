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

  # The mock gives the "impersonation-source" principal a token that is only
  # good for impersonation, not for bucket access.
  impersonationUrl = "http://localhost:${toString port}/v1/projects/-/serviceAccounts/sa@example.iam.gserviceaccount.com:generateAccessToken";
  impSourceUser = {
    type = "authorized_user";
    client_id = "impersonation-source";
    client_secret = "dummy";
    refresh_token = "dummy";
    token_uri = "http://localhost:${toString port}/token";
  };
  impSourceUserAdc = pkgs.writeText "imp-source-user-adc.json" (builtins.toJSON impSourceUser);

  # The mock's token endpoint returns 503 for this one.
  unavailableAdc = pkgs.writeText "unavailable-adc.json" (
    builtins.toJSON (impSourceUser // { client_id = "unavailable"; })
  );
  impUserAdc = pkgs.writeText "imp-user-adc.json" (
    builtins.toJSON {
      type = "impersonated_service_account";
      service_account_impersonation_url = impersonationUrl;
      delegates = [ "projects/-/serviceAccounts/delegate@example.iam.gserviceaccount.com" ];
      source_credentials = impSourceUser;
    }
  );

  # service_account keys, plain and as an impersonation source. Built with jq
  # so the generated key doesn't require import-from-derivation.
  saCreds =
    pkgs.runCommand "gcs-test-sa-creds"
      {
        nativeBuildInputs = [
          pkgs.openssl
          pkgs.jq
        ];
      }
      ''
        mkdir $out
        openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out key.pem
        sa() {
          jq -n --arg email "$1" --rawfile key key.pem \
            '{type: "service_account", client_email: $email, private_key: $key,
              token_uri: "http://localhost:${toString port}/token"}'
        }
        sa sa@example.iam.gserviceaccount.com > $out/sa.json
        sa impersonation-source@example.iam.gserviceaccount.com \
          | jq '{type: "impersonated_service_account",
                 service_account_impersonation_url: "${impersonationUrl}",
                 source_credentials: .}' > $out/imp-sa.json
      '';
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

      # === service accounts and impersonation ===
      def stats():
          return json.loads(machine.succeed("curl -sf http://localhost:${toString port}/_stats"))

      # A service-account key (self-signed JWT).
      SA = "GOOGLE_APPLICATION_CREDENTIALS=${saCreds}/sa.json"
      machine.succeed(f"nix store delete --ignore-liveness {PKG_A}")
      machine.succeed(f"{SA} nix copy --no-check-sigs --from '{url}' {PKG_A}")
      assert stats()["last_jwt"]["scope"].endswith("/devstorage.read_write"), stats()

      # The impersonation source on its own can't read the bucket (with a fresh
      # cache, since nix-cache-info is cached from earlier)...
      out = machine.fail(f"GOOGLE_APPLICATION_CREDENTIALS=${impSourceUserAdc} XDG_CACHE_HOME=$(mktemp -d) nix store info --store '{url}' 2>&1")
      assert "401" in out, out

      # ...but the service account it impersonates can, from user credentials...
      IMP_USER = "GOOGLE_APPLICATION_CREDENTIALS=${impUserAdc}"
      machine.succeed(f"nix store delete --ignore-liveness {PKG_A}")
      machine.succeed(f"{IMP_USER} nix copy --no-check-sigs --from '{url}' {PKG_A}")
      imp = stats()["last_impersonation"]
      assert imp["delegates"] == ["projects/-/serviceAccounts/delegate@example.iam.gserviceaccount.com"], imp
      assert imp["scope"] == ["https://www.googleapis.com/auth/devstorage.read_write"], imp

      # ...and from a service-account key, which then needs the cloud-platform scope.
      IMP_SA = "GOOGLE_APPLICATION_CREDENTIALS=${saCreds}/imp-sa.json"
      machine.succeed(f"nix store delete --ignore-liveness {PKG_A}")
      machine.succeed(f"{IMP_SA} nix copy --no-check-sigs --from '{url}' {PKG_A}")
      jwt = stats()["last_jwt"]
      assert jwt["iss"] == "impersonation-source@example.iam.gserviceaccount.com", jwt
      assert jwt["scope"] == "https://www.googleapis.com/auth/cloud-platform", jwt
      assert "delegates" not in stats()["last_impersonation"], stats()

      # === GCE metadata server ===
      # Without a credentials file, the token comes from the metadata server,
      # here the mock. (Without these variables, the first test above
      # shows that an unresolvable metadata.google.internal means no credentials.)
      def from_metadata_server(env):
          before = stats()["metadata_requests"]
          machine.succeed(f"nix store delete --ignore-liveness {PKG_A}")
          machine.succeed(f"{env} nix copy --no-check-sigs --from '{url}' {PKG_A}")
          assert stats()["metadata_requests"] == before + 1, stats()

      from_metadata_server("GCE_METADATA_HOST=localhost:${toString port}")
      # google-cloud-cpp's name for it, as a fallback. Empty variables count as
      # unset, so the empty GOOGLE_APPLICATION_CREDENTIALS falls through to here.
      from_metadata_server(
          "GOOGLE_APPLICATION_CREDENTIALS= GCE_METADATA_HOST= GCE_METADATA_ROOT=localhost:${toString port}"
      )

      # === a token endpoint outage is an error, not anonymous access ===
      # Treating it as "no credentials" would send the request without a
      # token, and report a misleading 401.
      out = machine.fail(
          f"GOOGLE_APPLICATION_CREDENTIALS=${unavailableAdc} XDG_CACHE_HOME=$(mktemp -d) "
          f"nix store info --download-attempts 1 --store '{url}' 2>&1"
      )
      assert "503" in out, out
      assert "while obtaining a GCP access token" in out, out
      assert "401" not in out, out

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

      # Force overlapping requests in both directions, including a short
      # final range and part. Distinct bytes expose reordered data.
      parallel = machine.succeed(
          "dd if=/dev/urandom of=/tmp/parallel bs=1M count=64 2>/dev/null && "
          "nix-store --add /tmp/parallel"
      ).strip()
      parallel_url = store_url(
          "parallel-cache",
          **{
              "compression": "none",
              "transfer-concurrency": "2",
              "multipart-upload-buffer-limit": str(10 * 1024 * 1024),
              "multipart-upload": "true",
              "multipart-threshold": str(5 * 1024 * 1024),
          }
      )
      machine.succeed(f"{ENV} nix copy --to '{parallel_url}' {parallel}")
      machine.succeed(f"nix store delete --ignore-liveness {parallel}")
      for fault, message in [("wrong_range", "invalid byte range"), ("changed_etag", "ETag changed")]:
          machine.succeed(f"curl -sf -X POST http://localhost:${toString port}/_{fault}")
          out = machine.fail(f"{ENV} nix copy --no-check-sigs --from '{parallel_url}' {parallel} 2>&1")
          assert message in out, out
      machine.succeed(f"{ENV} nix copy --no-check-sigs --from '{parallel_url}' {parallel}")
      machine.succeed(f"cmp /tmp/parallel {parallel}")

      # A failed multipart upload is aborted, once.
      broken_url = store_url(
          "broken-parts",
          **{"multipart-upload": "true", "multipart-threshold": str(5 * 1024 * 1024), "transfer-concurrency": "2"}
      )
      aborts = stats()["multipart_aborts"]
      out = machine.fail(f"{ENV} nix copy --to '{broken_url}' {large} 2>&1")
      assert "partNumber=1" in out and "HTTP error 400" in out, out
      assert stats()["multipart_aborts"] == aborts + 1, stats()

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
