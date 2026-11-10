# FSAL_CEPH WRITE donate and claim

## Problem

Zero-copy WRITE into libcephfs needs a Ceph `bufferlist` that **owns** the
payload past the NFS write callback. Ordinary recv buffers do not:

1. TCP recv lands in ntirpc `xdr_ioq_uv` pages marked `UIO_FLAG_FREE`.
2. After the compound resumes, `XDR_DESTROY` frees those pages.
3. A non-owning wrap (`ceph_bufferlist_wrap_iov` / static views) only borrows
   the iov until the callback returns — too short for Objecter/async write.

Donate/claim transfers ownership of the recv allocation into Ceph so the
async write path can keep the bytes until Ceph drops the last reference.

## When it is used

In `ceph_fsal_write2` with `zerocopy`, after building a `bufferlist`:

1. **Prefer upper-layer alloc** when WRITE decode already filled Ceph pages
   (`write_arg->iov_release == ceph_write_bl_release`). That path never
   donates; see [`upper_layer_write_alloc.md`](upper_layer_write_alloc.md).
2. Else if **`client_oc`** is on: fail the write. ObjectCacher needs Allocated
   pages; claim/wrap are not acceptable substitutes.
3. Else if the build has **`USE_FSAL_CEPH_FS_CLAIM_IO`**
   (`ceph_bufferlist_claim_iov` detected): try donate → claim.
4. Else (or if donate cannot map every iov): **`ceph_bufferlist_wrap_iov`**
   — borrow until the write callback (classic lifetime).

So donate/claim is the Objecter-oriented fallback when upper-layer alloc did
not run, claim_iov is available, and `client_oc` is off.

## Ownership model

| Stage | Owner |
|-------|--------|
| TCP recv | ntirpc UV (`UIO_FLAG_FREE`) |
| `xdr_ioq_donate_iovs` | Mark UV `UIO_FLAG_DONATED`; clear `FREE` |
| `ceph_bufferlist_claim_iov` | Ceph `buffer::raw` + custom deleter |
| `XDR_DESTROY` | Frees UV metadata only (skips `free_buffer`) |
| Last bufferhead / raw drop | `xdr_ioq_donate_deleter` frees the **allocation base** |

WRITE iov bases are often mid-UV (`vio_head` after RPC/COMPOUND headers).
The deleter must never `free(iov_base)`. It maps each claimed slice back to
the UV’s `vio_base` / allocation size and frees that base once (atomic
per-allocation refcount when several slices share one UV).

## Flow

```
write_arg->iov[] points into decode stream UVs (FREE)

xdr_ioq_donate_iovs(xdrs, iov, iovcnt)
  ├─ map every iov byte range to a FREE (or already DONATED) UV
  ├─ all-or-nothing: if any iov cannot be mapped, return NULL (no change)
  └─ set UIO_FLAG_DONATED, clear FREE; return cookie

ceph_bufferlist_claim_iov(iov, iovcnt, xdr_ioq_donate_deleter, cookie)
  └─ Ceph owns slices; deleter priv = cookie

ceph_ll_async_write(..., bl, ...)
  └─ consumes bl on entry (even on submit error)
```

### Donate

`xdr_ioq_donate_iovs` walks the ioq UVs behind the XDR stream and matches
each WRITE iov to a UV. Success marks those UVs donated and returns an
opaque `xdr_donate_cookie`. Failure returns NULL and leaves flags unchanged
(decode-copy paths that are not backed by FREE UVs cannot donate).

### Claim

`ceph_bufferlist_claim_iov` builds a bufferlist from the iovs and installs
`xdr_ioq_donate_deleter` so Ceph frees the UV allocation base when the last
slice of that allocation is released. The cookie is freed when every donated
segment has been released.

### Submit

`ceph_ll_async_write` takes ownership of the bufferlist when called. Do
**not** `xdr_ioq_donate_cancel` after a successful claim that was passed to
async write — including when submit returns an error. Ceph destroys the
consumed bl and runs the deleter.

## Failure and cancel

| Situation | Action |
|-----------|--------|
| Donate returns NULL | Fall back to `wrap_iov` (borrow until write CB) |
| `claim_iov` fails after donate | `xdr_ioq_donate_cancel` restores `FREE`, free cookie |
| Async write submit error after claim | Do **not** cancel; Ceph runs the deleter on bl destroy |

## Key symbols

| Symbol | Role |
|--------|------|
| `UIO_FLAG_DONATED` | UV payload owned by claim deleter; destroy skips `free_buffer` |
| `xdr_ioq_donate_iovs` | Mark backing UVs donated; return cookie |
| `xdr_ioq_donate_cancel` | Undo donate if claim/submit never took the buffers |
| `xdr_ioq_donate_deleter` | Claim deleter: free UV allocation base by refcount |
| `ceph_bufferlist_claim_iov` | Ceph API to adopt iovs with a custom deleter |
| `ceph_bufferlist_wrap_iov` | Non-owning view (short lifetime) |
| `USE_FSAL_CEPH_FS_CLAIM_IO` | CMake detect for `ceph_bufferlist_claim_iov` |

Implementation: ntirpc donate helpers in `libntirpc/src/xdr_ioq.c`; FSAL
wiring in `ceph_fsal_write2` (`FSAL_CEPH/handle.c`).

## Relationship to upper-layer alloc

Upper-layer alloc ([`upper_layer_write_alloc.md`](upper_layer_write_alloc.md))
puts the payload into Ceph pages during decode, so `write2` already has an
owned bufferlist cookie. Donate/claim exists for builds or requests where
that cookie is absent and Objecter-style claim is still useful.
