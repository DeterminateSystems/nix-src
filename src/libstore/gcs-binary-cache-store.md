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

### Examples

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
