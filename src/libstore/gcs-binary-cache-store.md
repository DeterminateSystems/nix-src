R"(

**Store URL format**: `gs://`*bucket-name*

This store allows reading and writing a [binary cache](@docroot@/protocols/binary-cache/index.md) stored in a Google Cloud Storage bucket.
It speaks the GCS [XML API], which is wire-compatible with S3, so it shares its multipart upload implementation and limits with the [S3 Binary Cache Store](@docroot@/store/types/s3-binary-cache-store.md).

[XML API]: https://cloud.google.com/storage/docs/xml-api/overview

### Authentication

Nix authenticates to GCS using [Application Default Credentials][adc].
The following sources are tried in order:

1. The file pointed to by the `GOOGLE_APPLICATION_CREDENTIALS` environment variable (a service-account key or `gcloud` user credentials).
2. `$CLOUDSDK_CONFIG/application_default_credentials.json`, otherwise `~/.config/gcloud/application_default_credentials.json` (created by `gcloud auth application-default login`).
3. The GCE/GKE metadata server, when running on Google Cloud.

Service-account, `authorized_user`, `external_account` (workload identity federation), and `impersonated_service_account` credentials are all accepted.
The latter are written by `gcloud auth application-default login --impersonate-service-account`; their source credentials must be user credentials or a service-account key.
For workload identity federation only the `file` and `url` subject-token sources are supported; the `aws` and `executable` sources are not.

If no credentials are found, requests are sent unauthenticated, which works for public buckets.

Requests always go to `https://storage.googleapis.com`; there is no way to configure another endpoint, so credentials are never sent elsewhere.

Other `gs://` URLs, such as those passed to `builtins.fetchurl`, `nix-prefetch-url` or used as tarball flake inputs, are authenticated the same way.
For `builtin:fetchurl` derivations (`<nix/fetchurl.nix>`), the credentials are those of the process doing the build, typically the Nix daemon.

[adc]: https://cloud.google.com/docs/authentication/application-default-credentials

### Permissions

For reading, the principal needs the `storage.objects.get` permission on the bucket (e.g. the `roles/storage.objectViewer` role).

For writing, the principal additionally needs `storage.objects.create`, and `storage.objects.delete` to overwrite existing objects.
With `multipart-upload`, it also needs `storage.multipartUploads.create`, and `storage.multipartUploads.abort` so that failed uploads can be cleaned up.
The `roles/storage.objectAdmin` role has all of these.

With `user-project`, the principal also needs `serviceusage.services.use` on that project.

Unlike the S3 store, a `403 Forbidden` response is reported as an error rather than treated as a missing file, so missing permissions show up as errors instead of cache misses.

### Parallel transfers

Set `transfer-concurrency` to a value between 2 and 16 to transfer several parts of one large object at a time.
The default is 1. This setting is separate from parallel substitution of different store paths.

For NARs with a compressed size of at least 64 MiB in the narinfo, Nix reads 16 MiB ranges and passes them to the decompressor in order.
The first range supplies the ETag used to condition subsequent requests.
Smaller NARs, unknown sizes and downloads with a configured `download-speed` limit use a single GET.
This setting applies to binary cache reads, not standalone `gs://` fetches.

Uploads still require `multipart-upload=true` and a file larger than `multipart-threshold`.
Nix computes the MD5 checksum of each part and sends it with that part's PUT request.
With parallel uploads, Nix can prepare the next part while earlier parts are in flight.

The `multipart-upload-buffer-limit` setting controls how many bytes of part data Nix buffers per upload.
The default is 256 MiB (268435456 bytes). Nix rounds down to a whole number of parts, always allowing at least one part even if it exceeds the limit.
For example, with 32 MiB parts the default allows eight requests at once.
To allow sixteen, set `transfer-concurrency=16` and `multipart-upload-buffer-limit=536870912`.
Other memory used by Nix and simultaneous uploads is additional.

Each parallel transfer uses separate HTTP/1.1 connections within the existing `http-connections` limit.
Consider the extra requests and memory use if several store paths transfer at once.

### Examples

- To enable parallel transfers with up to eight requests per object and 16 MiB upload parts:

  ```console
  $ nix copy --to 'gs://example-nix-cache?transfer-concurrency=8&multipart-upload=true&multipart-chunk-size=16777216' ./result
  $ nix copy --from 'gs://example-nix-cache?transfer-concurrency=8' /nix/store/...
  ```

- To upload to a GCS bucket using the ambient ADC credentials:

  ```console
  $ nix copy nixpkgs.hello --to gs://example-nix-cache
  ```

- To use a requester-pays bucket, billing the access to your project:

  ```console
  $ nix copy nixpkgs.hello \
    --to 'gs://example-nix-cache?user-project=my-billing-project'
  ```

)"
