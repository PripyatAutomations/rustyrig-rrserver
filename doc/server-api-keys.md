# API key persistence

Server provider keys are stored in the existing local master SQLite database,
in `server_api_keys(provider,secret,updated_at)`. Keys are not part of the
global resource catalog, service descriptions or exported client config.
The authenticated admin interface only lists provider IDs and presence; it
can set/remove a key, never read its value. Providers running locally may
use `rrserver_api_key_get()` to retrieve their own key.

On startup the preview-version `server-api-keys.ini` file, if present and
private, is imported using a transaction. Existing database values win.
The old file is removed only if migration commits successfully. Existing
local **client** keys remain in the client store and are not migrated.

**Security:** SQLite is plaintext at rest, as the earlier file was.
Protect the master DB, WAL, backups and filesystem permissions. Database
export/backup paths that expose whole DB files must be treated as sensitive.
Prepared statements prevent values being formatted into SQL strings; do not
enable unredacted SQL tracing in deployments with secrets.

The resource catalog holds only validated resource snapshots, content digests
and expiry information, never the key used to fetch them.
