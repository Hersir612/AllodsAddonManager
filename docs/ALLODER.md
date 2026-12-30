# Alloder integration

AAM uses a service to contact the Alloder gateway for metadata and archives. The desktop client loads the [user agreement](https://alloder.ru/terms) directly, checks the downloaded package and installs it locally. Only the service reads the upstream credential file.

## Desktop workflow

The Sources tab in Settings opens the current agreement and lets a player withdraw consent. The client reloads the document before each single or batch installation. It displays the author and license supplied by Alloder for each selected release. A missing license leaves rights with the author. A new edition or a change to the agreement text requires fresh acceptance. An unavailable or unrecognized document blocks the Alloder installation. Before each archive request in a batch, AAM rechecks the stored acceptance against the edition and digest shown to the player. A withdrawal in another window blocks subsequent downloads. A missing card is reported separately for that addon. Other sources remain independent.

Use `--alloder-terms` to print the current document and digest. After reviewing it, pass `--accept-alloder-terms=<digest>` with `--install`. A successful decision belongs to the local AAM user and applies across game profiles. AAM records the date, edition and digest in the settings database. A subsequent invocation checks the current digest against that record.

After acceptance the client requests the archive from the service using the ID and file revision shown during review. It rejects redirects. A changed file produces HTTP 409 and requires another review. The previous installation remains intact on failure. HTTP 429 pauses further downloads in this session for one minute.

The file revision is the lowercase SHA-256 of the entire validated file URL. The URL includes the addon ID. Alloder assigns a new URL when the file changes. The revision identifies that URL and provides no signature over the file contents. AAM records it in the local installation record alongside the version after a successful install. Existing installations without a revision continue to use version checks until they are next installed.

## Service

Use C++26, CMake, Ninja, Boost 1.86 or later with Boost.JSON, libarchive and OpenSSL. Use a separate Linux build directory. The server-only build does not require Qt.

```sh
cmake -S . -B build/server -G Ninja -DAAM_BUILD_SERVER=ON -DAAM_BUILD_CLIENT=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build/server
ctest --test-dir build/server --output-on-failure
```

The service exposes a small read-only interface.

| GET path | Result |
| --- | --- |
| `/health` | Checks the local process without contacting Alloder. |
| `/v1/alloder/addons?page=1&pageSize=100` | Returns a catalog page and page count. |
| `/v1/alloder/addons/1` | Returns attribution, history, file name and revision. |
| `/v1/alloder/addons/info/1,6` | Returns versions and known file revisions for up to 50 IDs. |
| `/v1/alloder/addons/1/download?revision=<revision>&tnc_read=true` | Returns the current archive after the caller confirms acceptance. |

### Refresh and invalidation

A single event loop owns the cache, rate limiter and active requests. Identical concurrent queries share a result. The service polls versions every minute.

Both polling and client cache misses use at most 20 IDs per Alloder request. The comma-separated list after `/addons/info/` is limited to 100 characters including commas. Each group sent to Alloder consumes one upstream call. Before sending the next group for a client, the service skips IDs that another request has already refreshed. Scheduled polls still check every group. The service combines the results for clients that submit up to 50 IDs. If a group fails, the client gets an error and successful groups remain cached. A background poll can continue with later groups after a failure. HTTP 429 stops further calls until the retry deadline.

The service checks all groups before requesting changed cards. It also checks catalog pages every five minutes and refreshes a card when it reaches one hour. If the catalog lacks file data, the service looks up missing identities for requested IDs. A poll never downloads packages. The client can retrieve an updated file even if the author reused the version label.

Missing IDs and card responses with HTTP 404 invalidate conflicting observations. A partial catalog page cannot establish an omission. The service rejects a late response that conflicts with newer data. A file request is bound to the reviewed revision. Once the URL changes, the old package is ineligible even if its bytes are still on disk.

The service accepts up to eight informational responses within the original request deadline and rejects protocol switches. Only the final response determines the result and retry delay. The service discards error bodies and processes their headers even when `Content-Length` exceeds the limit for a successful response.

### Archive cache

The service accepts only a validated ID, revision and affirmative `tnc_read` flag. It looks up the current URL itself. On a miss it sends the flag to Alloder with its own Basic credentials. The first request streams into a private temporary file. The service checks the ZIP structure and CRCs, rechecks the file identity and atomically publishes the file. It streams the verified archive to waiting clients. Concurrent requests for the same file share one transfer. An unchanged URL reuses the same archive even after a version label change or service restart.

The defaults are 64 MiB per archive, 256 MiB expanded, 16,384 entries and a 512 MiB disk cache with up to 512 archives. A fill reserves the maximum archive size. Eviction removes least recently used files first and excludes active readers. Idle files expire after seven days. The service removes orphaned temporary files at startup and during cleanup.

The service allows 270 upstream calls per rolling minute including downloads, leaving headroom below the stated 300 per IP. A cache hit needs no upstream archive request. HTTP 429 carries a retry delay. A conflicting metadata response or capacity limit can return HTTP 503. A failed upstream transfer can return HTTP 502. The client receives no upstream error body or authentication header.

## Operation

Inspect the service journal with `journalctl -u aam-server`. For every upstream HTTP response other than 200 the service records the original status and operation before translating errors for the client. A version check also records the ID count and list length. For example, `Alloder status=414 operation=versions ids=50 chars=140` indicates an oversized list. Logs omit addresses, IDs, filenames, headers and response bodies.

Deploy the service binary together with the matching systemd unit and Nginx template before distributing the new client. The unit creates a private cache directory and passes its path to the process as the second argument. For testing, use `aam-server <credential-directory> <cache-directory>` with two distinct, private directories. Run one instance per cache directory. Run the unit as the unprivileged user `aam`. Restrict TCP 8080 to the reverse proxy before starting the process. Render the Nginx template with the public domain and private backend address outside the source tree. Configure the certificate and renewal, test Nginx configuration, then reload it. Verify both health and a version request over HTTPS.

Provide the unit with a protected, read-only credential file containing the login on line one and password on line two. Use mode 0400 and keep it outside the checkout, client packages, routine guest backups and logs. The service reads the systemd credential copy at startup. Replace the source file atomically and restart the service for rotation. Do not pass values through command-line arguments or build definitions.

For a rollback restore the previously verified service binary and Nginx configuration, retest the configuration and repeat both HTTP checks. Restore a matching client and service together. The old service cannot provide the new archive endpoint.
