# Upper-layer WRITE allocation

## Problem

NFS WRITE payloads arrive on TCP into ntirpc receive buffers (`xdr_ioq_uv`).
For FSAL_CEPH zero-copy with ObjectCacher (`client_oc` + `zerocopy`), those
bytes must end up in **Ceph-allocated** pages. Copying from a generic recv
buffer into Ceph pages later is possible but wasteful, and mid-buffer
slices make ownership transfer awkward.

Upper-layer WRITE allocation asks Ceph for the destination pages **before**
the payload is fully pulled off the socket, then fills those pages directly.

## When it is active

All of the following must hold:

| Requirement | Source |
|-------------|--------|
| Build has `USE_FSAL_CEPH_FS_ALLOC_IO` | CMake finds `ceph_bufferlist_alloc` |
| FSAL advertises `allocate_own_write_buffer` | FSAL_CEPH `fs_info` when ALLOC_IO is built |
| CEPH config `zerocopy = true` | Runtime |
| FSAL config commits `nfs_write_payload_setup` | `ceph_conf_commit` when ZC + ALLOC_IO |
| Only CEPH + PSEUDO (+ MDCACHE) loaded | Exclusive mode (`nfs_write_payload_ceph_exclusive`) |

If alloc is unavailable or unset, WRITE decode uses the classic path
(`XDR_FILLBUFS`), and FSAL_CEPH may use donate/claim or wrap instead
(see [`fsal_ceph_write_donate.md`](fsal_ceph_write_donate.md)).

With `client_oc` and `zerocopy` together, config refuses the combo unless
this build has upper-layer alloc **and** libcephfs
`ceph_bufferlist_zerocopy_supports_oc()` returns non-zero at configure
time (`USE_FSAL_CEPH_FS_ZC_OC`). Libraries that still refuse ZC under
`client_oc` may export the probe and return 0 (or omit it). ObjectCacher
expects Allocated bufferlists on the typical WRITE path.

**Multi-FSAL:** the XDR `payload_alloc` hook is process-global (export is
unknown at decode). Enabling it therefore refuses any co-loaded data FSAL
other than PSEUDO/MDCACHE/CEPH, both when Ceph config commits and when a
later `fsal_load_init` tries to bring another FSAL in.

## End-to-end flow

```
TCP accept
  └─ nfs_write_payload_setup(NULL, xprt)
       └─ svc_vc_set_payload_defer(xprt, true, …)
            large LAST_FRAG: stage headers (+ optional prefix);
            leave remainder on the socket as sx_body_remain

Per request (before COMPOUND decode)
  └─ nfs_write_payload_setup(xdrs, xprt)
       └─ xdr_ioq_set_payload_alloc(xdrs, ceph_xdr_payload_alloc, …)

WRITE data decode (xdr_io_data_decode)
  └─ xdr_ioq_fill_payload(…)
       ├─ callback: ceph_bufferlist_alloc → iov + cookie (bl)
       ├─ copy any already-buffered body into those pages
       ├─ readv deferred sx_body_remain into the same pages
       └─ append UIO_FLAG_UPPER UVs; pull trailing compound bytes

nfs4_op_write / nfs3_write
  └─ forward iov + release/release_data into write_arg

ceph_fsal_write2
  └─ take cookie bl, clear release, ceph_ll_async_write(bl, …)
```

### 1. Payload defer on the VC

At TCP accept, and again when a request starts decode,
`ceph_write_payload_setup` enables **payload defer** on the transport:

```c
svc_vc_set_payload_defer(xprt, true, 0);  /* 0 → default stage size (256 KiB) */
```

For a large LAST_FRAG, the recv path stages RPC/COMPOUND headers (and up to
`hdr_stage_max` of payload) into a normal freeable UV. The rest of the body
stays on the socket as `sx_body_remain`; EPOLLIN is not rearmed until that
remainder is consumed or drained.

Defer must be enabled **before** the first recv on that xprt. Turning it on
mid-request after EPOLLIN was rearmed can race a concurrent recv into
`body_remain` and hang a worker in drain.

If fill never consumes the remainder, `svc_vc_drain_body_remain` discards it.
I/O failure on deferred `readv` / drain destroys the xprt so the stream does
not desync.

### 2. Register the allocator on the decode stream

When `xdrs` is non-NULL (request decode), setup installs:

```c
xdr_ioq_set_payload_alloc(xdrs, ceph_xdr_payload_alloc, NULL);
```

`xdr_ioq_has_payload_alloc(xdrs)` is how decode decides to use fill instead
of `XDR_FILLBUFS`.

### 3. Fill WRITE data into Ceph pages

After the WRITE op’s `data_len` is known, `xdr_io_data_decode` calls
`xdr_ioq_fill_payload`:

1. Invoke `ceph_xdr_payload_alloc` for `data_len` bytes → Ceph `bufferlist`
   pages, an `iov` view, and a release cookie.
2. Copy any payload already sitting in buffered UVs at the current stream
   position into those pages.
3. `readv` any VC-deferred remainder from the socket into the same pages.
4. Append `UIO_FLAG_UPPER` UVs for deferred ranges so `XDR_SETPOS` past
   `RNDUP(data_len)` works, then pull any trailing compound bytes (e.g.
   GETATTR after WRITE) into a normal FREE UV for continued decode.

On success, Ganesha owns `iov` / `cookie` / `release`. The release function
(`ceph_write_bl_release`) puts the bufferlist if WRITE never consumes it.

**Important:** if a payload_alloc callback is registered and fill fails,
decode must **not** fall back to `XDR_FILLBUFS`. Deferred body is invisible
to `IOVCOUNT`; the old `-1 → u_int` opaque path would desync the stream.

Without defer, fill still works: the full body was already received into
FREE UVs and is memcpy’d into Ceph pages (one copy, but still Ceph-owned
buffers for ObjectCacher).

### 4. FSAL consumes the cookie

`nfs4_op_write` / `nfs3_write` pass `release` / `release_data` into
`write_arg`. In `ceph_fsal_write2`, when `iov_release` is
`ceph_write_bl_release`, the FSAL takes the bufferlist cookie, clears
release so XDR free will not put after submit, and calls
`ceph_ll_async_write`. No donate/claim is needed on this path.

## Key symbols

| Symbol | Role |
|--------|------|
| `UIO_FLAG_UPPER` | UV whose `vio_base` is upper-owned; `XDR_DESTROY` skips `free_buffer` |
| `xdr_ioq_set_payload_alloc` | Register allocator on the decode stream |
| `xdr_ioq_has_payload_alloc` | True when fill should be used |
| `xdr_ioq_fill_payload` | Alloc → copy buffered body → `readv` deferred remainder |
| `svc_vc_set_payload_defer` | Stage only `hdr_stage_max` of a large LAST_FRAG |
| `svc_vc_body_remain` / `svc_vc_readv_body` | Deferred body still on the socket |
| `svc_vc_drain_body_remain` | Discard leftover body if decode did not fill |
| `nfs_write_payload_setup` | Ganesha hook (accept + per-request) |
| `fso_allocate_own_write_buffer` | FSAL capability bit |
| `ceph_write_payload_setup` | FSAL_CEPH implementation of the hook |
| `ceph_xdr_payload_alloc` | Allocates Ceph pages for fill |

## Buffer ownership / leak notes

Ceph-allocated pages appear on these paths:

| Path | Alloc | Release |
|------|-------|---------|
| Upper-layer WRITE (`fill_payload`) | `ceph_bufferlist_alloc` | `ceph_write_bl_release` / FSAL takes cookie into `ceph_ll_async_write` |
| ZC READ reply | `ceph_ll_async_read` gifts `bl` | `ceph_zc_iov_release` after MSG_ZEROCOPY / XDR destroy |
| Donate/claim WRITE | no alloc; claim existing UVs | Ceph deleter / wrap lifetime |

Other leak-prone spots (WRITE cookie transferred onto `write_arg`, then
`write_data` freed without calling `iov_release`) are handled in
`nfs3_write` / `nfs4_op_write` free paths. Args that still hold the cookie
are released by `xdr_io_data` `XDR_FREE`. Early `write2` exits after the
cookie is taken but before `ceph_ll_async_write` would leak the local `bl`;
current code submits immediately after take so that does not happen.

## Relationship to other paths

- **Donate/claim** ([`fsal_ceph_write_donate.md`](fsal_ceph_write_donate.md)):
  transfers existing recv UV ownership into Ceph after decode. Used when
  upper-layer alloc did not supply a cookie (and `client_oc` is off).
- **Socket TX zerocopy** ([`socket_zerocopy.md`](socket_zerocopy.md)):
  independent kernel `MSG_ZEROCOPY` for **send** of NFS replies; not the
  same as this WRITE recv path.
