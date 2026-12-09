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
and access to the original bucket while those keys are live. If mail ever spans
independently configured buckets or storage nodes, finding the correct backend
will require a stable storage locator; a format version alone cannot locate it.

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
`after_persist` with external delivery off and local recipients for SMTP writes. Legacy local files, attachment paths and non-SMTP writes stay on the
existing provider. No production configuration or S3 behavior is changed.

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
