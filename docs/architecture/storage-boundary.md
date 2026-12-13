# Storage objects and MIME metadata

`framework/storage/i_storage_provider.h` exposes generic read/write stream interfaces.
The default read stream buffers bytes; the default write stream adapts append operations.
Neither needs local files, mmap, nor the buffered upload implementation. Local bounded
downloads now live in `local_file_download_stream.h`. The mail storage application adapters layer mail object layouts over these generic
providers; the provider interface itself has no mail identifiers or key builders.

`entities/mime_part.h` contains the MIME data model. `common/mime_tree.h` parses MIME and
encodes/decodes existing sidecar JSON without file IO. `IMimeMetadataStore` controls cache
lookup and publication; cache misses, old metadata versions, and cache exceptions fall back
to parsing the supplied source. Cache failures do not reject a readable message.

`IObjectMetadataCache` is a separate optional provider capability. Local and distributed
file providers explicitly implement it with the existing `.mime` format and atomic
same-directory rename. The asynchronous provider decorator forwards the capability to its
inner provider. Other providers can omit it: SMTP, IMAP, submission, and Webmail parse
source bytes without reading or creating a local file named after an object key. Remote
providers do not gain synchronous network metadata requests as a side effect of this change.

The path-only overloads in `mime_parser.h` preserve legacy local sidecar callers. New
provider-aware callers use `mime_metadata_store_for(provider)` and pass the resulting store
to `load_mime_tree`, `save_mime_tree`, or `ensure_mime_tree`. A null provider explicitly
selects the legacy local adapter. A real provider without the capability never selects it.
IMAP SEARCH also keeps local-body fallback only when no provider exists; a provider read
error cannot redirect the lookup into the local filesystem.

`mail_system::storage::IMailObjectKeyLayout` is a separate application capability.
Application provider adapters preserve each backend's legacy body/attachment layout,
filename spelling and per-instance sequence. Application helpers fail explicitly if the
capability is absent. The asynchronous application adapter forwards the same inner policy,
so wrapping a provider does not reset its counter. Distributed object placement resolves
the complete relative key with the existing generic hash operation.

Storage configuration and its JSON parsing live under `mail_system/back/storage/`.
Existing JSON names and defaults are unchanged. `protorelay_mail_storage` contains the
application layout code and links generic storage without the database or mail runtime.

`storage_boundary_test` covers an opaque provider key colliding with a real local sidecar,
cache version upgrades, exception isolation, decorator capability forwarding, and concurrent
local cache publication. Existing MIME parser tests exercise legacy JSON compatibility.

`mail_object_key_layout_test` checks legacy key vectors, generic placement, configuration parsing, decorator lifetime and metadata forwarding. Remote provider checks construct layouts without performing HTTP requests.

## Persisted body locator

| Body layout | Value stored in `mails.body_path` | How it is read |
| --- | --- | --- |
| Historical single file or whole object | The existing file path or object key | The configured shard provider opens the whole MIME |
| Local rolling segment | `local-segment-v1/<segment>/<offset>/<length>/<mail_id>` | The local segment reader validates the referenced frame and returns its exact MIME |
| S3 split write | `mail-split-v1/...` root key | The S3 mail reader follows the manifest or reads its raw variant and returns the exact MIME |
| Explicit store identity | `mail-store-v1/<store_id>/<committed-key>` | The mail layer selects the registered source and passes the inner key to it |

These are values in the same column, not different schemas. The layout prefix
is not a shard, bucket or root selector: historical file paths and S3 object keys
are not interchangeable, and the configured shard still has to select a compatible
provider and the original storage. A missing provider never turns a versioned key
into a filesystem path for IMAP FETCH or SEARCH. To roll back a layout, stop new
writes but keep compatible readers and the referenced storage until all live
references have been retired. An explicit `mail-store-v1` envelope selects a source,
not a database shard; it does not change historical locators. Cross-backend
migration is not a config-only switch.

## Explicit body sources (opt-in)

`storage.body_routing.sources` is a startup-only catalog. Each entry has a unique,
1–32 character `id` (lowercase ASCII letters, digits, `-`, `_`), and a `kind` of
`local_file`, `local_segment`, or `s3_split`. Local entries name an existing `root`;
`local_segment` can also use `max_batch_records`, `max_segment_bytes`, and
`batch_wait_ms`. S3 entries provide a separate `s3` config with explicit endpoint,
bucket and credentials. Before startup, place `.protorelay-store-id` in each root
or bucket with the exact ID (an optional final newline is allowed). The service
checks this marker; it never creates it for a missing or replacement source.

`storage.body_routing.smtp_write_source` selects one source for incoming SMTP.
Omit it to register readers without producing routed locators. Enable writes only
in the supported single-shard MySQL configuration with `after_persist`, without
external delivery, trusted relay, or a conflicting legacy experiment. IMAP APPEND,
Webmail direct submission, attachments, and historical unmarked values continue
using their legacy provider. A routed locator is no more than 255 bytes, with a
canonical inner key: `file-v1/<mail_id>/<nonce>`, `local-segment-v1/…`, or a
`mail-split-v1/…` root. The tags are not physical path components on disk.

Deploy compatible readers before enabling writes. Serve the same ID on every
process that may read that body; the ID identifies the data, not the endpoint,
mount path, or DB shard. Changing how that source is reached is safe only if it
still serves the same namespace and bytes. Provision different data under a new
ID; never reuse an old one. Invalid/missing routes fail closed. Routed reads do
not use legacy `.mime` sidecars; MIME parsing uses the selected source's bytes.
Routing does not add file sharing, replication, or automatic failover. Turning off writes
keeps the catalog and the required readers in place; older binaries cannot safely
read routed locators. Do not retire an ID while SQL, journals, or required backups
refer to it. The marker is an accidental-remapping check, not evidence against a
cloned marker, a lost body, or an inconsistent restore.

## S3 SMTP split objects

Database, routing, and storage configuration select the backends a process uses.
`storage.s3.split_smtp_attachments` is a separate write policy for new incoming
SMTP mail, off by default. Enable it only with the S3 provider, a single DB/storage
shard, a MySQL DB and `after_persist`.

Readers choose the format per record, not from the write policy: a `mails.body_path`
without the `mail-split-v1/` prefix uses the historical whole-MIME path/key. A key
with that prefix points to a versioned root whose manifest distinguishes the raw
and split variants. No separate DB format column is needed. Turning the option off
stops new split writes but does not change existing keys. Keep a compatible reader
and access to the original bucket while those keys are live. For new mail spanning
independent buckets or storage nodes, use explicit source IDs; a format version
alone cannot locate the original bucket.

The root object contains a versioned manifest and the raw MIME skeleton. Base64
payloads of explicit attachments in unambiguous CRLF multipart messages become
separate immutable objects. Everything else stays in the root; unsupported or
ambiguous MIME uses the raw variant. Readers rebuild the exact wire bytes and check
sizes and SHA-256. The `.mime` cache is not a manifest. Attachment object keys are
private to each mail attempt; cross-mail deduplication, targeted IMAP range reads,
and a decoded Webmail attachment view are outside this format's initial scope.
A missing or invalid root or part fails reconstruction of the whole logical MIME;
it is not read as a message with one attachment omitted. IMAP FETCH for affected
body data returns `NO Mail data unavailable`; a root failure can also prevent a
size lookup. Consumers that need the original bytes, such as outbound delivery,
cannot use the root object alone as the original message.

The upload scheduler admits work by mail count and retained bytes; up to 16 initially
ready objects or a 2 ms delay forms a dispatch batch. `storage.s3.split_upload_concurrency`
sets the active PUT limit (default four; one provides a serial comparison).
This is not an S3 transaction. Each mail's parts must finish before its root PUT,
and the root must succeed before the mail can be indexed in the DB. Commit and
SMTP acknowledgment still apply to one mail. A result-unknown write must not make
cleanup delete an object that could be referenced; unconfirmed objects may require
orphan reconciliation. Use separate benchmarks for legacy PUT, split serial PUT,
and split batched PUT; this change does not assume splitting will be faster than
one PUT for every workload.

## Experimental local rolling segments

`ENABLE_LOCAL_SEGMENT_STORAGE` is off by default. In a separate experiment build,
`storage.local_segment.root` attaches the reader to the local provider and
`write_smtp` chooses whether *new* SMTP bodies are written to that root. Both SMTP
and IMAP must use the same root; an exclusive writer lock allows one writer and
any number of readers on that machine. Provision the root's parent before
startup. The experiment requires plain MySQL, one shard without overrides, and
`after_persist` with external delivery off and local recipients for SMTP writes.
With `write_smtp` enabled, both the stock `PersistentQueue` and the durable SMTP
spool write new SMTP MIME only as `local-segment-v1`; the publication mode does
not choose a body layout. The same provider reads historical local files using
stored keys. Attachment paths and non-SMTP writes stay on the existing provider.
No production configuration or S3 behavior is changed.

Segments store complete MIME as length- and checksum-framed records. The writer
bounds staged bytes, queued work and batch age, and rolls before exceeding the
segment size limit. The segment and a new segment's directory entry are synced
before the connection receives a final `local-segment-v1/` locator. That locator
stores segment ID, offset, length and mail ID in the existing `mails.body_path`;
no extra lookup index is needed. Only then can the mail be published in MySQL.

Restart opens a new segment. A failed batch exposes no new DB locator and the
writer stops using the affected segment; it never appends past a suspect tail or
truncates a previous segment. DB references determine visibility, while frame
validation determines integrity. Deletes and failed uploads can leave unreferenced
bytes; the experiment never unlinks a shared segment in response to one message's
deletion. The experiment uses POSIX `fsync`; process restarts do not validate
drive-cache flushes or power-loss behavior. Reclamation, backup/restore,
migration, and wider protocol coverage must be addressed before treating this as
a production deployment option. A possible
future compactor can reclaim low-live-ratio segments after switching references
atomically and waiting for old readers.

## Experimental durable metadata publication journal

`DurablePublishQueue` is an independent local disk queue used by the opt-in
[SMTP fixture](../mail-system/architecture/persistence-completion.md#回环实验本地持久入队后的-smtp-回执).
The producer supplies a stable mail ID, a storage namespace, an opaque **committed**
body locator, and a versioned publication payload after body commit and metadata
finalization. The generic journal rejects provisional local segment keys but does
not open, parse, rewrite, or reclaim the body. Its metadata offsets are not MIME
offsets. The original SMTP fixture requires a final local-segment locator.
The separate routed profile requires a valid `mail-store-v1` locator and a
configured matching source; its journal can contain both file and segment or
object locators. Both profiles check the embedded mail ID and copy the locator
unchanged into `mails.body_path`. IMAP resolves that column, not the journal.
No SMTP default changes.

Use a dedicated existing directory on a local filesystem with one locked owner.
The versioned, checksummed journal uses bounded rolling metadata segments (16 MiB
by default, a 128 MiB segment byte budget, and a 65,536-record window above the
contiguous publish watermark, including sparse completions). An append batch
fits in one segment. Sync the segment and, for a new segment, its directory
entry before making its ending offset authoritative. Replace the state file
with a synced temporary file, same-directory rename and directory sync.

`publish.state` carries both the durable write boundary and the publication
state: a contiguous watermark and a bitmap of confirmed commits above it
(default maximum 8 KiB). No separate read or dispatch cursor is authoritative.
For example, confirmations 1–3 and 9–12 need only 4–8 replayed. A confirmed
hole closure folds the following run into the watermark in the same snapshot.
A v1 snapshot reads as an empty bitmap and upgrades on the next state update;
no metadata segment is rewritten. Older binaries cannot read v2 snapshots.
Memory admission, dispatch, and an ambiguous commit never set a completion bit.

On reopen the journal verifies the committed range and re-establishes the
state directory barrier. It trims an active tail or removes a new file only when
it is provably beyond the recorded write boundary. Damage within the committed
range is an error. At-least-once replay preserves the record's stable ID; a
consumer must be idempotent if it committed but the checkpoint did not survive.
A sync failure poisons the open queue; the caller must reopen rather than assuming
rollback. Reclaim can remove sealed **metadata** segments covered by the durable
publish checkpoint. The current segment stays until rotation. Limits bound
admission, not the lifetime of any referenced body, and these tests do not
establish physical power-loss durability.

SMTP body writes go through `MailBodyWriter::open_smtp` and the provider's
`IWriteStream`. Only a successful `CommittedMailBody` result populates
`mail.body_path`; the key used to open a stream is not a publication reference.
Streams that assign a final locator at commit use `ICommittedMailBodyLocator`.
Reads use `IStorageProvider` with the stored locator, independent of the current
write policy. The provider resolves it to a file, an object, or an indexed extent.
This does not change the repository's SQL publication contract. Existing
`local-segment-v1` locators contain physical offsets and
are not rewritten by this journal. If body compaction is needed, a future
version can use logical segment/slot keys and a provider-owned immutable index
per segment generation.
Copy live records and validate the new index off the read path; only publication
of the generation pointer needs a short conditional update or atomic replacement.
Keep the old generation available until pinned readers are done and protect both
DB-visible and pending-journal references. A table or file can back the generation
mapping; readers should not have to take a lock for the duration of a segment
rewrite. Existing physical locators continue to use their compatible reader.
