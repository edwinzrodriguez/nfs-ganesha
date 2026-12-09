// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * Copyright © 2012, CohortFS, LLC.
 * Author: Adam C. Emerson <aemerson@linuxbox.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License
 * as published by the Free Software Foundation; either version 3 of
 * the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301 USA
 *
 * -------------
 */

/**
 * @file   FSAL_CEPH/handle.c
 * @author Adam C. Emerson <aemerson@linuxbox.com>
 * @date   Mon Jul  9 15:18:47 2012
 *
 * @brief Interface to handle functionality
 *
 * This function implements the interfaces on the struct
 * fsal_obj_handle type.
 */

#include "config.h"
#ifdef LINUX
#include <sys/sysmacros.h> /* for makedev(3) */
#endif
#include <fcntl.h>
#include <limits.h>
#include <sys/xattr.h>
#ifdef HAVE_LINUX_FSCRYPT_H
#include <linux/fscrypt.h>
#endif
#include <cephfs/libcephfs.h>
#ifdef USE_FSAL_CEPH_FS_ZEROCOPY_IO
#include <cephfs/ceph_buffer.h>
#if defined(USE_FSAL_CEPH_FS_CLAIM_IO) || defined(USE_FSAL_CEPH_FS_ALLOC_IO)
#include <rpc/xdr_ioq.h>
#include <rpc/svc.h>
#endif
#ifdef USE_FSAL_CEPH_FS_ALLOC_IO
#include "gsh_rpc.h"
#endif
#endif
#include "fsal.h"
#include "fsal_types.h"
#include "fsal_convert.h"
#include "fsal_api.h"
#include "internal.h"
#include "nfs_exports.h"
#include "sal_data.h"
#include "statx_compat.h"
#include "nfs_core.h"
#include "linux/falloc.h"

/* anti-bug pattern: does not take typename (considered unsafe) */
#define safe_sizeof(v) (size##of v)

#include "gsh_lttng/gsh_lttng.h"
#if defined(USE_LTTNG) && !defined(LTTNG_PARSING)
#include "gsh_lttng/generated_traces/fsal_ceph.h"
#endif /* LTTNG_PARSING */

/*
 * If the inode has a mode that doesn't allow writes, then the follow-on
 * setxattr for setting the security context can fail. We set this flag
 * in op_ctx->fsal_private after a create to indicate that the setxattr
 * should be done as root.
 */
#define CEPH_SETXATTR_AS_ROOT ((void *)(-1UL))

/**
 * @brief Release an object
 *
 * This function destroys the object referred to by the given handle
 *
 * @param[in] obj_hdl The object to release
 *
 * @return FSAL status codes.
 */

static void ceph_fsal_release(struct fsal_obj_handle *obj_hdl)
{
	/* The private 'full' handle */
	struct ceph_handle *obj =
		container_of(obj_hdl, struct ceph_handle, handle);
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);

	if (obj_hdl->type == REGULAR_FILE) {
		fsal_status_t st;

		st = close_fsal_fd(obj_hdl, &obj->fd.fsal_fd, false);

		if (FSAL_IS_ERROR(st)) {
			LogCrit(COMPONENT_FSAL,
				"Could not close hdl 0x%p, status %s error %s(%d)",
				obj_hdl, fsal_err_txt(st), strerror(st.minor),
				st.minor);
		}
	}
	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_release, TRACE_DEBUG,
			    "CEPH release handle. fileid: {}", obj_hdl->fileid);

	if (obj != export->root)
		deconstruct_handle(obj);
}

/**
 * @brief Look up an object by name
 *
 * This function looks up an object by name in a directory.
 *
 * @param[in]  dir_pub The directory in which to look up the object.
 * @param[in]  path    The name to look up.
 * @param[out] obj_pub The looked up object.
 *
 * @return FSAL status codes.
 */
static fsal_status_t ceph_fsal_lookup(struct fsal_obj_handle *dir_pub,
				      const char *path,
				      struct fsal_obj_handle **obj_pub,
				      struct fsal_attrlist *attrs_out)
{
	/* Generic status return */
	int rc = 0;
	/* Stat output */
	struct ceph_statx stx = { 0 };
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	struct ceph_handle *dir =
		container_of(dir_pub, struct ceph_handle, handle);
	struct ceph_handle *file;
	struct ceph_handle *obj = NULL;
	struct Inode *i = NULL;
	struct Inode *ii = NULL;
	struct ceph_mount_info *cmount;
	/* Ceph mount */
	struct ceph_mount *cm;
	/* place-holder for userid & key - ceph client pool */
	char *user_id, *key;
	uint32_t idx;
	char hash_str[1024] = { 0 };
	vinodeno_t vi;

	user_id = key = NULL;

	LogFullDebug(COMPONENT_FSAL, "Lookup %s", path);

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_lookup, TRACE_DEBUG,
				   "Lookup. path: {}", TP_STR(path));

	/*
	 * After lookup for child inode in parent cmount, child inode can't be
	 * used in different cmount if parent and child doesn't belong to
	 * same cmount. To address this open a copy of child inode in it's own
	 * cmount and construct handle for child.
	 */
	cmount = ceph_fsal_get_cmount(export, dir);

	rc = fsal_ceph_ll_lookup(cmount, dir->i, path, &i, &stx, !!attrs_out,
				 &op_ctx->creds);
	if (rc < 0) {
		return ceph2fsal_error(rc);
	}

	if (CephFSM.clnts_per_pool > 1 && CephFSM.multi_mnts_perexp) {
		sprintf(hash_str, "%u %s\n", (unsigned int)dir->ceph_clnt_num,
			path);
		idx = fsal_hash_string_to_bucket(hash_str,
						 CephFSM.clnts_per_pool);

		LogFullDebug(COMPONENT_FSAL,
			     "parent cmoount = %u newobj cmount = %u",
			     dir->ceph_clnt_num, idx);

		printf("parent cmoount = %u newobj cmount = %u",
		       dir->ceph_clnt_num, idx);
		if (idx != dir->ceph_clnt_num) {
			ceph_client_pool_lookup(export->fs_name, idx, &user_id,
						&key);
			cm = ceph_fsal_cmount_lookup(export, user_id, key);
			if (cm == NULL)
				cm = ceph_fsal_cmount_create(export, user_id,
							     key);
			if (cm == NULL) {
				LogCrit(COMPONENT_FSAL,
					"Failed to create child cmount for lookup %s (clnt %u)",
					path, idx);
				if (i != NULL)
					ceph_ll_put(cmount, i);
				return fsalstat(ERR_FSAL_SERVERFAULT, 0);
			}

			vi.ino.val = stx.stx_ino;
			vi.snapid.val = stx.stx_dev;

			rc = ceph_ll_lookup_vino(cm->cmount, vi, &ii);
			if (rc)
				return ceph2fsal_error(rc);

			LogFullDebug(COMPONENT_FSAL,
				     "Got new inode for obj = %s", path);

			if (i != NULL)
				ceph_ll_put(cmount, i);
			i = ii;
		}
	}

	construct_handle(&stx, i, export, &obj);

	if (attrs_out != NULL)
		ceph2fsal_attributes(&stx, attrs_out);

	if (CephFSM.clnts_per_pool > 1 && CephFSM.multi_mnts_perexp) {
		file = container_of(&obj->handle, struct ceph_handle, handle);
		file->ceph_clnt_num = idx;
	}

	*obj_pub = &obj->handle;

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_lookup, TRACE_DEBUG,
				   "Lookup. path: {}, handle: {}, ino: {}",
				   TP_STR(path), &obj->handle, stx.stx_ino);

	return fsalstat(0, 0);
}

static int ceph_fsal_get_sec_label(struct ceph_handle *handle,
				   struct fsal_attrlist *attrs)
{
	int rc = 0;
	/* Ceph mount */
	struct ceph_mount_info *cmount;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);

	if (FSAL_TEST_MASK(attrs->request_mask, ATTR4_SEC_LABEL) &&
	    op_ctx_export_has_option(EXPORT_OPTION_SECLABEL_SET)) {
		char label[NFS4_OPAQUE_LIMIT];
		struct user_cred root_creds = {};

		cmount = ceph_fsal_get_cmount(export, handle);

		/*
		 * It's possible that the user won't have permission to fetch
		 * the xattrs, so use root creds to get them since it's
		 * supposed to be part of the inode metadata.
		 */

		rc = fsal_ceph_ll_getxattr(cmount, handle->i,
					   export->sec_label_xattr, label,
					   NFS4_OPAQUE_LIMIT, &root_creds);
		if (rc < 0) {
			/* If there's no label then just do zero-length one */
			if (rc != -ENODATA)
				goto out_err;
			rc = 0;
		}

		attrs->sec_label.slai_data.slai_data_len = rc;
		gsh_free(attrs->sec_label.slai_data.slai_data_val,
			 MEM_COMP_FSAL);
		if (rc > 0) {
			attrs->sec_label.slai_data.slai_data_val =
				gsh_memdup(label, rc, MEM_COMP_FSAL);
			FSAL_SET_MASK(attrs->valid_mask, ATTR4_SEC_LABEL);
		} else {
			attrs->sec_label.slai_data.slai_data_val = NULL;
			FSAL_UNSET_MASK(attrs->valid_mask, ATTR4_SEC_LABEL);
		}
	}
out_err:
	return rc;
}

/**
 * @brief Read a directory
 *
 * This function reads the contents of a directory (excluding . and
 * .., which is ironic since the Ceph readdir call synthesizes them
 * out of nothing) and passes dirent information to the supplied
 * callback.
 *
 * @param[in]  dir_pub     The directory to read
 * @param[in]  whence      The cookie indicating resumption, NULL to start
 * @param[in]  dir_state   Opaque, passed to cb
 * @param[in]  cb          Callback that receives directory entries
 * @param[out] eof         True if there are no more entries
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_readdir(struct fsal_obj_handle *dir_pub,
				       fsal_cookie_t *whence, void *dir_state,
				       fsal_readdir_cb cb, attrmask_t attrmask,
				       bool *eof)
{
	/* Generic status return */
	int rc = 0;
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' directory handle */
	struct ceph_handle *dir =
		container_of(dir_pub, struct ceph_handle, handle);
	/* The director descriptor */
	struct ceph_dir_result *dir_desc = NULL;
	/* Cookie marking the start of the readdir */
	uint64_t start = 0;
	/* ceph_statx want mask */
	unsigned int want = attrmask2ceph_want(attrmask);
	/* Return status */
	fsal_status_t fsal_status = { ERR_FSAL_NO_ERROR, 0 };
	/* local rfiles in target dir */
	uint64_t rfiles = 0;
	/* Ceph mount */
	struct ceph_mount_info *cmount;

	cmount = ceph_fsal_get_cmount(export, dir);

	rc = fsal_ceph_ll_opendir(cmount, dir->i, &dir_desc, &op_ctx->creds);

	if (rc < 0)
		return ceph2fsal_error(rc);

	if (whence != NULL)
		start = *whence;

	ceph_seekdir(cmount, dir_desc, start);

	while (!(*eof)) {
		struct ceph_statx stx;
		struct dirent de;
		struct Inode *i = NULL;

		rc = fsal_ceph_readdirplus(cmount, dir_desc, dir->i, &de, &stx,
					   want, 0, &i, &op_ctx->creds);
		if (rc < 0) {
			fsal_status = ceph2fsal_error(rc);
			goto closedir;
		} else if (rc == 1) {
			struct ceph_handle *obj;
			struct fsal_attrlist attrs;
			enum fsal_dir_result cb_rc;

			/* skip . and .. */
			if ((strcmp(de.d_name, ".") == 0) ||
			    (strcmp(de.d_name, "..") == 0)) {
				/* Deref inode here as we reference inode in
				 * libcephfs readdir_r_cb. The other inodes
				 * gets deref in deconstruct_handle.
				 */
				if (i != NULL)
					ceph_ll_put(cmount, i);

				continue;
			}

			construct_handle(&stx, i, export, &obj);

			fsal_prepare_attrs(&attrs, attrmask);
			ceph2fsal_attributes(&stx, &attrs);

			rc = ceph_fsal_get_sec_label(obj, &attrs);
			if (rc < 0) {
				fsal_status = ceph2fsal_error(rc);
				/* release the prepared attrs */
				fsal_release_attrs(&attrs);
				/* release the handle, which will release the
				 * inode ref */
				obj->handle.obj_ops->release(&obj->handle);
				goto closedir;
			}

			cb_rc = cb(de.d_name, &obj->handle, &attrs, dir_state,
				   de.d_off);

			fsal_release_attrs(&attrs);

			/* Read ahead not supported by this FSAL. */
			if (cb_rc >= DIR_READAHEAD)
				goto closedir;
			rfiles += 1;

		} else if (rc == 0) {
			*eof = true;
		} else {
			/* Can't happen */
			abort();
		}
	}

	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_readdir, TRACE_DEBUG,
			    "Readdir. fileid: {}, rfiles: {}", dir_pub->fileid,
			    rfiles);

closedir:

	CEPH_FSAL_TIME_CALL(CEPH_STAT_RELEASEDIR,
			    rc = ceph_ll_releasedir(cmount, dir_desc));

	if (rc < 0)
		fsal_status = ceph2fsal_error(rc);

	return fsal_status;
}

/**
 * @brief Create a directory
 *
 * This function creates a new directory.
 *
 * For support_ex, this method will handle attribute setting. The caller
 * MUST include the mode attribute and SHOULD NOT include the owner or
 * group attributes if they are the same as the op_ctx->cred.
 *
 * @param[in]     dir_hdl               Directory in which to create the
 *                                      directory
 * @param[in]     name                  Name of directory to create
 * @param[in]     attrib                Attributes to set on newly created
 *                                      object
 * @param[out]    new_obj               Newly created object
 * @param[in,out] parent_pre_attrs_out  Optional attributes for parent dir
 *                                      before the operation. Should be atomic.
 * @param[in,out] parent_post_attrs_out Optional attributes for parent dir
 *                                      after the operation. Should be atomic.
 *
 * @note On success, @a new_obj has been ref'd
 *
 * @return FSAL status.
 */

static fsal_status_t
ceph_fsal_mkdir(struct fsal_obj_handle *dir_hdl, const char *name,
		struct fsal_attrlist *attrib, struct fsal_obj_handle **new_obj,
		struct fsal_attrlist *attrs_out,
		struct fsal_attrlist *parent_pre_attrs_out,
		struct fsal_attrlist *parent_post_attrs_out)
{
	/* Generic status return */
	int rc = 0;
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' directory handle */
	struct ceph_handle *dir =
		container_of(dir_hdl, struct ceph_handle, handle);
	struct ceph_mount *cm, *cmPrt;
	struct ceph_mount_info *cmount;
	/* place-holder for userid & key - ceph client pool */
	char *user_id, *key;
	uint32_t idx;
	char hash_str[1024] = { 0 };
	vinodeno_t vi;
	/* Stat result */
	struct ceph_statx stx;
	mode_t unix_mode;
	/* Newly created object */
	struct ceph_handle *obj = NULL;
	struct ceph_handle *file;
	struct Inode *i = NULL;
	struct Inode *idir = NULL;
	fsal_status_t status;
	int retval = 0;

	unix_mode = fsal2unix_mode(attrib->mode) &
		    ~op_ctx->fsal_export->exp_ops.fs_umask(op_ctx->fsal_export);

#ifdef CEPHFS_POSIX_ACL
	/* If the parent directory has a default POSIX ACL with named
	 * user/group entries use mode 0777 for the mkdir syscall.
	 * CephFS intersects the inherited mask with the new directory's group
	 * permission bits, so a restrictive unix_mode (e.g. 0755 from umask
	 * 022) would clip the mask to r-x and suppress write for named
	 * users/groups default ACL.
	 */
	{
		acl_t def_acl = NULL;
		int acl_rc;

		acl_rc = ceph_get_posix_acl(export, dir, ACL_EA_DEFAULT,
					    &def_acl);
		if (acl_rc >= 0 && def_acl != NULL) {
			/* valid default ACLs, use mode 0777 */
			unix_mode = 0777;
			acl_free((void *)def_acl);
		}
	}
#endif /* CEPHFS_POSIX_ACL */

	LogFullDebug(COMPONENT_FSAL, "mode = %o unix_mode = %o, uid=%d gid=%d",
		     attrib->mode, unix_mode, (int)op_ctx->creds.caller_uid,
		     (int)op_ctx->creds.caller_gid);

	if (CephFSM.clnts_per_pool > 1 && CephFSM.multi_mnts_perexp) {
		if (!ceph_client_pool_lookup(export->fs_name,
					     dir->ceph_clnt_num, &user_id,
					     &key) ||
		    user_id == NULL || key == NULL) {
			LogCrit(COMPONENT_FSAL,
				"No CEPH_USERS credentials for mkdir parent %s (clnt %u)",
				name, dir->ceph_clnt_num);
			return fsalstat(ERR_FSAL_SERVERFAULT, 0);
		}
		cmPrt = ceph_fsal_cmount_lookup(export, user_id, key);
		if (cmPrt == NULL)
			cmPrt = ceph_fsal_cmount_create(export, user_id, key);
		if (cmPrt == NULL) {
			LogCrit(COMPONENT_FSAL,
				"Failed to resolve parent cmount for mkdir %s (clnt %u)",
				name, dir->ceph_clnt_num);
			return fsalstat(ERR_FSAL_SERVERFAULT, 0);
		}
		cmount = cmPrt->cmount;
		idir = dir->i;

		sprintf(hash_str, "%u %s\n", (unsigned int)dir->ceph_clnt_num,
			name);
		idx = fsal_hash_string_to_bucket(hash_str,
						 CephFSM.clnts_per_pool);

		LogFullDebug(COMPONENT_FSAL,
			     "parent cmoount = %u newdir cmount = %u",
			     dir->ceph_clnt_num, idx);

		if (idx != dir->ceph_clnt_num) {
			if (!ceph_client_pool_lookup(export->fs_name, idx,
						     &user_id, &key) ||
			    user_id == NULL || key == NULL) {
				LogCrit(COMPONENT_FSAL,
					"No CEPH_USERS credentials for mkdir %s (clnt %u)",
					name, idx);
				return fsalstat(ERR_FSAL_SERVERFAULT, 0);
			}
			cm = ceph_fsal_cmount_lookup(export, user_id, key);
			if (cm == NULL)
				cm = ceph_fsal_cmount_create(export, user_id,
							     key);
			if (cm == NULL) {
				LogCrit(COMPONENT_FSAL,
					"Failed to create child cmount for mkdir %s (clnt %u)",
					name, idx);
				return fsalstat(ERR_FSAL_SERVERFAULT, 0);
			}

			vi.ino.val = dir->key.hhdl.chk_ino;
			vi.snapid.val = dir->key.hhdl.chk_snap;

			retval = ceph_ll_lookup_vino(cm->cmount, vi, &idir);
			if (retval < 0)
				return ceph2fsal_error(retval);
			cmount = cm->cmount;
			LogFullDebug(COMPONENT_FSAL,
				     "Got new parent dir inode of obj = %s",
				     name);
		}
	} else {
		cmount = export->cmount;
		idir = dir->i;
	}

	rc = fsal_ceph_ll_mkdir(cmount, idir, name, unix_mode, &i, &stx,
				!!attrs_out, &op_ctx->creds);
	if (rc < 0)
		return ceph2fsal_error(rc);

	construct_handle(&stx, i, export, &obj);

	if (CephFSM.clnts_per_pool > 1 && CephFSM.multi_mnts_perexp) {
		file = container_of(&obj->handle, struct ceph_handle, handle);
		file->ceph_clnt_num = idx;
		if (idx != dir->ceph_clnt_num && (idir != NULL))
			ceph_ll_put(cmount, idir);
	}

	*new_obj = &obj->handle;

	/* We handled the mode above. */
	FSAL_UNSET_MASK(attrib->valid_mask, ATTR_MODE);

	if (attrib->valid_mask) {
		/* Now per support_ex API, if there are any other attributes
		 * set, go ahead and get them set now.
		 *
		 * Must use root creds to override some permissions checks
		 * when the mode is not writeable (e.g. when setxattr'ing
		 * security labels).
		 */
		op_ctx->fsal_private = CEPH_SETXATTR_AS_ROOT;
		status = (*new_obj)->obj_ops->setattr2(*new_obj, false, NULL,
						       attrib);
		op_ctx->fsal_private = NULL;

		if (FSAL_IS_ERROR(status)) {
			/* Release the handle we just allocated. */
			LogFullDebug(COMPONENT_FSAL, "setattr2 status=%s",
				     fsal_err_txt(status));
			(*new_obj)->obj_ops->release(*new_obj);
			*new_obj = NULL;
		} else if (attrs_out != NULL) {
			/*
			 * We ignore errors here. The mkdir and setattr
			 * succeeded, so we don't want to return error if the
			 * getattrs fails. We'll just return no attributes
			 * in that case.
			 */
			(*new_obj)->obj_ops->getattrs(*new_obj, attrs_out);
		}
	} else {
		status = fsalstat(ERR_FSAL_NO_ERROR, 0);

		if (attrs_out != NULL) {
			/* Since we haven't set any attributes other than what
			 * was set on create, just use the stat results we used
			 * to create the fsal_obj_handle.
			 */
			ceph2fsal_attributes(&stx, attrs_out);
		}
	}

	FSAL_SET_MASK(attrib->valid_mask, ATTR_MODE);

	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_mkdir, TRACE_DEBUG,
			    "MKdir. name: {}, handle: {}, ino: {}",
			    TP_STR(name), &obj->handle, stx.stx_ino);

	return status;
}

/**
 * @brief Create a special file
 *
 * This function creates a new special file.
 *
 * For support_ex, this method will handle attribute setting. The caller
 * MUST include the mode attribute and SHOULD NOT include the owner or
 * group attributes if they are the same as the op_ctx->cred.
 *
 * @param[in]     dir_hdl  Directory in which to create the object
 * @param[in]     name     Name of object to create
 * @param[in]     nodetype Type of special file to create
 * @param[in]     dev      Major and minor device numbers for block or
 *                         character special
 * @param[in]     attrib   Attributes to set on newly created object
 * @param[out]    new_obj  Newly created object
 *
 * @note On success, @a new_obj has been ref'd
 *
 * @return FSAL status.
 */
static fsal_status_t ceph_fsal_mknode(
	struct fsal_obj_handle *dir_hdl, const char *name,
	object_file_type_t nodetype, struct fsal_attrlist *attrib,
	struct fsal_obj_handle **new_obj, struct fsal_attrlist *attrs_out,
	struct fsal_attrlist *parent_pre_attrs_out,
	struct fsal_attrlist *parent_post_attrs_out)
{
#ifdef USE_FSAL_CEPH_MKNOD
	/* Generic status return */
	int rc = 0;
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' directory handle */
	struct ceph_handle *dir =
		container_of(dir_hdl, struct ceph_handle, handle);
	/* Newly opened file descriptor */
	struct Inode *i = NULL;
	/* Status after create */
	struct ceph_statx stx;
	mode_t unix_mode;
	dev_t unix_dev = 0;
	/* Newly created object */
	struct ceph_handle *obj;
	fsal_status_t status;

	unix_mode = fsal2unix_mode(attrib->mode) &
		    ~op_ctx->fsal_export->exp_ops.fs_umask(op_ctx->fsal_export);

	switch (nodetype) {
	case BLOCK_FILE:
		unix_mode |= S_IFBLK;
		unix_dev = makedev(attrib->rawdev.major, attrib->rawdev.minor);
		break;
	case CHARACTER_FILE:
		unix_mode |= S_IFCHR;
		unix_dev = makedev(attrib->rawdev.major, attrib->rawdev.minor);
		break;
	case FIFO_FILE:
		unix_mode |= S_IFIFO;
		break;
	case SOCKET_FILE:
		unix_mode |= S_IFSOCK;
		break;
	default:
		LogMajor(COMPONENT_FSAL, "Invalid node type in FSAL_mknode: %d",
			 nodetype);
		return fsalstat(ERR_FSAL_INVAL, EINVAL);
	}

	rc = fsal_ceph_ll_mknod(export->cmount, dir->i, name, unix_mode,
				unix_dev, &i, &stx, !!attrs_out,
				&op_ctx->creds);
	if (rc < 0)
		return ceph2fsal_error(rc);

	construct_handle(&stx, i, export, &obj);

	*new_obj = &obj->handle;

	/* We handled the mode and rawdev above. */
	FSAL_UNSET_MASK(attrib->valid_mask, ATTR_MODE | ATTR_RAWDEV);

	if (attrib->valid_mask) {
		/* Now per support_ex API, if there are any other attributes
		 * set, go ahead and get them set now.
		 */
		op_ctx->fsal_private = CEPH_SETXATTR_AS_ROOT;
		status = (*new_obj)->obj_ops->setattr2(*new_obj, false, NULL,
						       attrib);
		op_ctx->fsal_private = NULL;
		if (FSAL_IS_ERROR(status)) {
			/* Release the handle we just allocated. */
			LogFullDebug(COMPONENT_FSAL, "setattr2 status=%s",
				     fsal_err_txt(status));
			(*new_obj)->obj_ops->release(*new_obj);
			*new_obj = NULL;
		}
	} else {
		status = fsalstat(ERR_FSAL_NO_ERROR, 0);

		if (attrs_out != NULL) {
			/* Since we haven't set any attributes other than what
			 * was set on create, just use the stat results we used
			 * to create the fsal_obj_handle.
			 */
			ceph2fsal_attributes(&stx, attrs_out);
		}
	}

	FSAL_SET_MASK(attrib->valid_mask, ATTR_MODE);

	GSH_AUTO_TRACEPOINT(
		fsal_ceph, ceph_mknod, TRACE_DEBUG,
		"Mknode. name: {}, node type: {}, handle: {}, ino: {}",
		TP_STR(name), nodetype, &obj->handle, stx.stx_ino);

	return status;
#else
	return fsalstat(ERR_FSAL_NOTSUPP, ENOTSUP);
#endif
}

/**
 * @brief Create a symbolic link
 *
 * This function creates a new symbolic link.
 *
 * For support_ex, this method will handle attribute setting. The caller
 * MUST include the mode attribute and SHOULD NOT include the owner or
 * group attributes if they are the same as the op_ctx->cred.
 *
 * @param[in]     dir_hdl               Directory in which to create the object
 * @param[in]     name                  Name of object to create
 * @param[in]     link_path             Content of symbolic link
 * @param[in]     attrib                Attributes to set on newly created
 *                                      object
 * @param[out]    new_obj               Newly created object
 * @param[in,out] parent_pre_attrs_out  Optional attributes for parent dir
 *                                      before the operation. Should be atomic.
 * @param[in,out] parent_post_attrs_out Optional attributes for parent dir
 *                                      after the operation. Should be atomic.
 *
 * @note On success, @a new_obj has been ref'd
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_symlink(
	struct fsal_obj_handle *dir_hdl, const char *name,
	const char *link_path, struct fsal_attrlist *attrib,
	struct fsal_obj_handle **new_obj, struct fsal_attrlist *attrs_out,
	struct fsal_attrlist *parent_pre_attrs_out,
	struct fsal_attrlist *parent_post_attrs_out)
{
	/* Generic status return */
	int rc = 0;
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' directory handle */
	struct ceph_handle *dir =
		container_of(dir_hdl, struct ceph_handle, handle);
	/* Stat result */
	struct ceph_statx stx;
	struct Inode *i = NULL;
	/* Newly created object */
	struct ceph_handle *obj = NULL;
	fsal_status_t status;

	rc = fsal_ceph_ll_symlink(export->cmount, dir->i, name, link_path, &i,
				  &stx, !!attrs_out, &op_ctx->creds);
	if (rc < 0)
		return ceph2fsal_error(rc);

	construct_handle(&stx, i, export, &obj);

	*new_obj = &obj->handle;

	/* We handled the mode above. */
	FSAL_UNSET_MASK(attrib->valid_mask, ATTR_MODE);

	if (attrib->valid_mask) {
		/* Now per support_ex API, if there are any other attributes
		 * set, go ahead and get them set now.
		 */
		op_ctx->fsal_private = CEPH_SETXATTR_AS_ROOT;
		status = (*new_obj)->obj_ops->setattr2(*new_obj, false, NULL,
						       attrib);
		op_ctx->fsal_private = NULL;
		if (FSAL_IS_ERROR(status)) {
			/* Release the handle we just allocated. */
			LogFullDebug(COMPONENT_FSAL, "setattr2 status=%s",
				     fsal_err_txt(status));
			(*new_obj)->obj_ops->release(*new_obj);
			*new_obj = NULL;
		}
	} else {
		status = fsalstat(ERR_FSAL_NO_ERROR, 0);

		if (attrs_out != NULL) {
			/* Since we haven't set any attributes other than what
			 * was set on create, just use the stat results we used
			 * to create the fsal_obj_handle.
			 */
			ceph2fsal_attributes(&stx, attrs_out);
		}
	}

	FSAL_SET_MASK(attrib->valid_mask, ATTR_MODE);

	return status;
}

/**
 * @brief Retrieve the content of a symlink
 *
 * This function allocates a buffer, copying the symlink content into
 * it.
 *
 * @param[in]  link_pub    The handle for the link
 * @param[out] content_buf Buffdesc for symbolic link
 * @param[in]  refresh     true if the underlying content should be
 *                         refreshed.
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_readlink(struct fsal_obj_handle *link_pub,
					utf8string *content_buf, bool refresh)
{
	/* Generic status return */
	int rc = 0;
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' directory handle */
	struct ceph_handle *link =
		container_of(link_pub, struct ceph_handle, handle);
	/* Pointer to the Ceph link content */
	char content[PATH_MAX];

	rc = fsal_ceph_ll_readlink(export->cmount, link->i, content, PATH_MAX,
				   &op_ctx->creds);
	if (rc < 0)
		return ceph2fsal_error(rc);

	/* XXX in Ceph through 1/2016, ceph_ll_readlink returns the
	 * length of the path copied (truncated to 32 bits) in rc,
	 * and it cannot exceed the passed buffer size
	 */
	copy_into_utf8string(content_buf, content, rc);

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Freshen and return attributes
 *
 * This function freshens and returns the attributes of the given
 * file.
 *
 * @param[in]  handle_pub Object to interrogate
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_getattrs(struct fsal_obj_handle *handle_pub,
					struct fsal_attrlist *attrs)
{
	/* Generic status return */
	int rc = 0;
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' directory handle */
	struct ceph_handle *handle =
		container_of(handle_pub, struct ceph_handle, handle);
	/* Stat buffer */
	struct ceph_statx stx;
	/* Ceph mount */
	struct ceph_mount_info *cmount;
#ifdef CEPHFS_POSIX_ACL
	/* Object file type */
	bool is_dir;
#endif /* CEPHFS_POSIX_ACL */

	cmount = ceph_fsal_get_cmount(export, handle);
	rc = fsal_ceph_ll_getattr(cmount, handle->i, &stx, CEPH_STATX_ATTR_MASK,
				  &op_ctx->creds);
	if (rc < 0)
		goto out_err;

	rc = ceph_fsal_get_sec_label(handle, attrs);
	if (rc < 0)
		goto out_err;

#ifdef CEPHFS_POSIX_ACL
	if (attrs->request_mask & ATTR_ACL) {
		is_dir = (bool)(handle_pub->type == DIRECTORY);
		rc = ceph_get_acl(export, handle, is_dir, stx.stx_mode, attrs);
		if (rc < 0) {
			LogDebug(COMPONENT_FSAL, "failed to get acl: %d", rc);
			goto out_err;
		}
	}
#endif /* CEPHFS_POSIX_ACL */

	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_getattrs, TRACE_DEBUG,
			    "Getattrs. ino: {}, size: {}, mode: {}",
			    stx.stx_ino, stx.stx_size, stx.stx_mode);

	ceph2fsal_attributes(&stx, attrs);
	return fsalstat(ERR_FSAL_NO_ERROR, 0);
out_err:
	if (attrs->request_mask & ATTR_RDATTR_ERR) {
		/* Caller asked for error to be visible. */
		attrs->valid_mask = ATTR_RDATTR_ERR;
	}
	return ceph2fsal_error(rc);
}

/**
 * @brief Create a hard link
 *
 * This function creates a link from the supplied file to a new name
 * in a new directory.
 *
 * @param[in] handle_pub  File to link
 * @param[in] destdir_pub Directory in which to create link
 * @param[in] name        Name of link
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_link(
	struct fsal_obj_handle *handle_pub, struct fsal_obj_handle *destdir_pub,
	const char *name, struct fsal_attrlist *destdir_pre_attrs_out,
	struct fsal_attrlist *destdir_post_attrs_out)
{
	/* Generic status return */
	int rc = 0;
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' object handle */
	struct ceph_handle *handle =
		container_of(handle_pub, struct ceph_handle, handle);
	/* The private 'full' destination directory handle */
	struct ceph_handle *destdir =
		container_of(destdir_pub, struct ceph_handle, handle);

	rc = fsal_ceph_ll_link(export->cmount, handle->i, destdir->i, name,
			       &op_ctx->creds);
	if (rc < 0)
		return ceph2fsal_error(rc);

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Rename a file
 *
 * This function renames a file, possibly moving it into another
 * directory.  We assume most checks are done by the caller.
 *
 * @param[in]     olddir_pub            Source directory
 * @param[in]     old_name              Original name
 * @param[in]     newdir_pub            Destination directory
 * @param[in]     new_name              New name
 * @param[in,out] olddir_pre_attrs_out  Optional attributes for olddir dir
 *                                      before the operation. Should be atomic.
 * @param[in,out] olddir_post_attrs_out Optional attributes for olddir dir
 *                                      after the operation. Should be atomic.
 * @param[in,out] newdir_pre_attrs_out  Optional attributes for newdir dir
 *                                      before the operation. Should be atomic.
 * @param[in,out] newdir_post_attrs_out Optional attributes for newdir dir
 *                                      after the operation. Should be atomic.
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_rename(
	struct fsal_obj_handle *obj_hdl, struct fsal_obj_handle *olddir_pub,
	const char *old_name, struct fsal_obj_handle *newdir_pub,
	const char *new_name, struct fsal_attrlist *olddir_pre_attrs_out,
	struct fsal_attrlist *olddir_post_attrs_out,
	struct fsal_attrlist *newdir_pre_attrs_out,
	struct fsal_attrlist *newdir_post_attrs_out)
{
	/* Generic status return */
	int rc = 0;
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' object handle */
	struct ceph_handle *olddir =
		container_of(olddir_pub, struct ceph_handle, handle);
	/* The private 'full' destination directory handle */
	struct ceph_handle *newdir =
		container_of(newdir_pub, struct ceph_handle, handle);

	rc = fsal_ceph_ll_rename(export->cmount, olddir->i, old_name, newdir->i,
				 new_name, &op_ctx->creds);
	if (rc < 0) {
		/*
		 * RFC5661, section 18.26.3 - renaming on top of a non-empty
		 * directory should return NFS4ERR_EXIST.
		 */
		if (rc == -ENOTEMPTY)
			rc = -EEXIST;
		return ceph2fsal_error(rc);
	}

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Remove a name
 *
 * This function removes a name from the filesystem and possibly
 * deletes the associated file.  Directories must be empty to be
 * removed.
 *
 * @param[in]     dir_pub               Parent directory
 * @param[in]     name                  Name to remove
 * @param[in]     obj_hdl               The object being removed
 * @param[in,out] parent_pre_attrs_out  Optional attributes for parent dir
 *                                      before the operation. Should be atomic.
 * @param[in,out] parent_post_attrs_out Optional attributes for parent dir
 *                                      after the operation. Should be atomic.
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_unlink(
	struct fsal_obj_handle *dir_pub, struct fsal_obj_handle *obj_pub,
	const char *name, struct fsal_attrlist *parent_pre_attrs_out,
	struct fsal_attrlist *parent_post_attrs_out)
{
	/* Generic status return */
	int rc = 0;
	/* Ceph mount */
	struct ceph_mount_info *cmount;
	/* The private 'full' export */
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* The private 'full' object handle */
	struct ceph_handle *dir =
		container_of(dir_pub, struct ceph_handle, handle);

	LogFullDebug(COMPONENT_FSAL, "Unlink %s, I think it's a %s", name,
		     object_file_type_to_str(obj_pub->type));

	cmount = ceph_fsal_get_cmount(export, dir);
	if (obj_pub->type != DIRECTORY) {
		rc = fsal_ceph_ll_unlink(cmount, dir->i, name, &op_ctx->creds);
	} else {
		rc = fsal_ceph_ll_rmdir(cmount, dir->i, name, &op_ctx->creds);
	}

	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "Unlink %s returned %s (%d)", name,
			 strerror(-rc), -rc);
		return ceph2fsal_error(rc);
	}

	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_unlink, TRACE_DEBUG,
			    "Unlink. name: {}, type: {}", TP_STR(name),
			    obj_pub->type);

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

static fsal_status_t ceph_close_my_fd(struct ceph_fd *my_fd)
{
	fsal_status_t status = fsalstat(ERR_FSAL_NO_ERROR, 0);
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);

	if (my_fd->fd != NULL && my_fd->fsal_fd.openflags != FSAL_O_CLOSED) {
		int rc;

		CEPH_FSAL_TIME_CALL(CEPH_STAT_CLOSE,
				    rc = ceph_ll_close(export->cmount,
						       my_fd->fd));

		if (rc < 0) {
			/*
			 * We expect -ENOTCONN errors on shutdown. Ignore
			 * them so we don't spam the logs.
			 */
			if (rc == -ENOTCONN && admin_shutdown)
				rc = 0;
			status = ceph2fsal_error(rc);
		}
		my_fd->fd = NULL;
		my_fd->fsal_fd.openflags = FSAL_O_CLOSED;
	} else {
		status = fsalstat(ERR_FSAL_NOT_OPENED, 0);
	}

	return status;
}

/**
 * @brief Function to open an fsal_obj_handle's global file descriptor.
 *
 * @param[in]  obj_hdl     File on which to operate
 * @param[in]  openflags   New mode for open
 * @param[out] fd          File descriptor that is to be used
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_reopen_func(struct fsal_obj_handle *obj_hdl,
				      fsal_openflags_t openflags,
				      struct fsal_fd *fsal_fd)
{
	struct ceph_handle *myself;
	struct ceph_fd *my_fd;
	int posix_flags = 0;
	Fh *fd;
	fsal_status_t status = { ERR_FSAL_NO_ERROR, 0 };
	int rc;
	struct ceph_export *export;
	struct ceph_mount_info *cmount;
	struct user_cred root_creds = {};

	export = container_of(op_ctx->fsal_export, struct ceph_export, export);
	myself = container_of(obj_hdl, struct ceph_handle, handle);
	my_fd = container_of(fsal_fd, struct ceph_fd, fsal_fd);

	fsal2posix_openflags(openflags, &posix_flags);

	LogFullDebug(COMPONENT_FSAL,
		     "my_fd->fd = %p openflags = %x, posix_flags = %x",
		     my_fd->fd, openflags, posix_flags);

	cmount = ceph_fsal_get_cmount(export, myself);
	/* call with root creds */
	rc = fsal_ceph_ll_open(cmount, myself->i, posix_flags, &fd,
			       &root_creds);

	if (rc < 0) {
		LogFullDebug(COMPONENT_FSAL, "open failed with %s",
			     strerror(-rc));
		status = ceph2fsal_error(rc);
	} else {
		if (my_fd->fd != NULL) {
			/* File was previously open, close old fd */
			LogFullDebug(COMPONENT_FSAL, "close failed with %s",
				     strerror(-rc));
			CEPH_FSAL_TIME_CALL(CEPH_STAT_CLOSE,
					    rc = ceph_ll_close(cmount,
							       my_fd->fd));

			if (rc < 0) {
				LogFullDebug(COMPONENT_FSAL,
					     "close failed with %s",
					     strerror(-rc));

				status = ceph2fsal_error(rc);
				/** @todo - what to do about error here... */
			}
		}

		/* Save the file descriptor, make sure we only save the
		 * open modes that actually represent the open file.
		 */
		LogFullDebug(COMPONENT_FSAL, "fd = %p, new openflags = %x", fd,
			     openflags);
		my_fd->fd = fd;
		my_fd->fsal_fd.openflags = FSAL_O_NFS_FLAGS(openflags);
	}

	return status;
}

/**
 * @brief Function to close an fsal_obj_handle's global file descriptor.
 *
 * @param[in]  obj_hdl     File on which to operate
 * @param[in]  fd          File handle to close
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_close_func(struct fsal_obj_handle *obj_hdl,
				     struct fsal_fd *fd)
{
	return ceph_close_my_fd(container_of(fd, struct ceph_fd, fsal_fd));
}

/**
 * @brief Close a file
 *
 * This function closes a file, freeing resources used for read/write
 * access and releasing capabilities.
 *
 * @param[in] obj_hdl File to close
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_close(struct fsal_obj_handle *obj_hdl)
{
	fsal_status_t status;
	/* The private 'full' object handle */
	struct ceph_handle *handle =
		container_of(obj_hdl, struct ceph_handle, handle);

	status = close_fsal_fd(obj_hdl, &handle->fd.fsal_fd, false);

	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_close, TRACE_DEBUG,
			    "Unlink. fileid: {}", obj_hdl->fileid);

	return status;
}

void ceph_free_state(struct state_t *state)
{
	struct ceph_fd *my_fd;

	my_fd = &container_of(state, struct ceph_state_fd, state)->ceph_fd;

	destroy_fsal_fd(&my_fd->fsal_fd);

	gsh_free(state, MEM_COMP_STATE);
}

/**
 * @brief Allocate a state_t structure
 *
 * Note that this is not expected to fail since memory allocation is
 * expected to abort on failure.
 *
 * @param[in] exp_hdl               Export state_t will be associated with
 * @param[in] state_type            Type of state to allocate
 * @param[in] related_state         Related state if appropriate
 *
 * @returns a state structure.
 */

struct state_t *ceph_alloc_state(struct fsal_export *exp_hdl,
				 enum state_type state_type,
				 struct state_t *related_state)
{
	struct state_t *state;
	struct ceph_fd *my_fd;

	state = init_state(gsh_calloc(1, sizeof(struct ceph_state_fd),
				      MEM_COMP_STATE),
			   ceph_free_state, state_type, related_state);

	my_fd = &container_of(state, struct ceph_state_fd, state)->ceph_fd;

	init_fsal_fd(&my_fd->fsal_fd, FSAL_FD_STATE, op_ctx->fsal_export);
	my_fd->fd = NULL;

	return state;
}

/**
 * @brief Merge a duplicate handle with an original handle
 *
 * This function is used if an upper layer detects that a duplicate
 * object handle has been created. It allows the FSAL to merge anything
 * from the duplicate back into the original.
 *
 * The caller must release the object (the caller may have to close
 * files if the merge is unsuccessful).
 *
 * @param[in]  orig_hdl  Original handle
 * @param[in]  dupe_hdl Handle to merge into original
 *
 * @return FSAL status.
 *
 */

static fsal_status_t ceph_fsal_merge(struct fsal_obj_handle *orig_hdl,
				     struct fsal_obj_handle *dupe_hdl)
{
	fsal_status_t status = { ERR_FSAL_NO_ERROR, 0 };

	if (orig_hdl->type == REGULAR_FILE && dupe_hdl->type == REGULAR_FILE) {
		/* We need to merge the share reservations on this file.
		 * This could result in ERR_FSAL_SHARE_DENIED.
		 */
		struct ceph_handle *orig, *dupe;

		orig = container_of(orig_hdl, struct ceph_handle, handle);
		dupe = container_of(dupe_hdl, struct ceph_handle, handle);

		/* This can block over an I/O operation. */
		status = merge_share(orig_hdl, &orig->share, &dupe->share);
	}

	return status;
}

static bool ceph_check_verifier_stat(struct ceph_statx *stx,
				     fsal_verifier_t verifier)
{
	uint32_t verf_hi, verf_lo;

	memcpy(&verf_hi, verifier, sizeof(uint32_t));
	memcpy(&verf_lo, verifier + sizeof(uint32_t), sizeof(uint32_t));

	LogFullDebug(COMPONENT_FSAL,
		     "Passed verifier %" PRIx32 " %" PRIx32
		     " file verifier %" PRIx32 " %" PRIx32,
		     verf_hi, verf_lo, (uint32_t)stx->stx_atime.tv_sec,
		     (uint32_t)stx->stx_mtime.tv_sec);

	return stx->stx_atime.tv_sec == verf_hi &&
	       stx->stx_mtime.tv_sec == verf_lo;
}

static fsal_status_t ceph_open2_by_handle(struct fsal_obj_handle *obj_hdl,
					  struct state_t *state,
					  fsal_openflags_t openflags,
					  enum fsal_create_mode createmode,
					  fsal_verifier_t verifier,
					  struct fsal_attrlist *attrs_out)
{
	struct ceph_fd *my_fd = NULL;
	struct fsal_fd *fsal_fd;
	struct ceph_handle *myself;
	fsal_status_t status = { ERR_FSAL_NO_ERROR, 0 };
	fsal_openflags_t old_openflags;
	bool truncated = openflags & FSAL_O_TRUNC;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	struct ceph_mount_info *cmount;

	myself = container_of(obj_hdl, struct ceph_handle, handle);

	if (state != NULL)
		my_fd = &container_of(state, struct ceph_state_fd, state)
				 ->ceph_fd;
	else
		my_fd = &myself->fd;

	fsal_fd = &my_fd->fsal_fd;

	/* Indicate we want to do fd work (can't fail since not reclaiming) */
	fsal_start_fd_work_no_reclaim(fsal_fd);

	old_openflags = my_fd->fsal_fd.openflags;

	if (state != NULL) {
		/* Prepare to take the share reservation, but only if we are
		 * called with a valid state (if state is NULL the caller is a
		 * stateless create such as NFS v3 CREATE and we're just going
		 * to ignore share reservation stuff).
		 */

		/* Now that we have the mutex, and no I/O is in progress so we
		 * have exclusive access to the share's fsal_fd, we can look at
		 * its openflags. We also need to work the share reservation so
		 * take the obj_lock. NOTE: This is the ONLY sequence where both
		 * a work_mutex and the obj_lock are taken, so there is no
		 * opportunity for ABBA deadlock.
		 *
		 * Note that we do hold the obj_lock over an open and a close
		 * which is longer than normal, but the previous iteration of
		 * the code held the obj lock (read granted) over whole I/O
		 * operations... We don't block over I/O because we've assured
		 * that no I/O is in progress or can start before proceeding
		 * past the above while loop.
		 */
		PTHREAD_RWLOCK_wrlock(&obj_hdl->obj_lock);

		/* Now check the new share. */
		status = check_share_conflict(&myself->share, openflags, false);

		if (FSAL_IS_ERROR(status)) {
			LogDebug(COMPONENT_FSAL,
				 "check_share_conflict returned %s",
				 fsal_err_txt(status));
			goto exit;
		}
	}

	/* Check for a genuine no-op open. That means we aren't trying to
	 * create, the file is already open in the same mode with the same
	 * deny flags, and we aren't trying to truncate. In this case we want
	 * to avoid bouncing the fd. In the case of JUST changing the deny mode
	 * or an replayed exclusive create, we might bounce the fd when we could
	 * have avoided that, but those scenarios are much less common.
	 */
	if (FSAL_O_NFS_FLAGS(openflags) == FSAL_O_NFS_FLAGS(old_openflags) &&
	    truncated == false && createmode == FSAL_NO_CREATE) {
		LogFullDebug(COMPONENT_FSAL,
			     "no-op reopen2 my_fd->fd = %p openflags = %x",
			     my_fd->fd, openflags);
		goto exit;
	}

	/* No share conflict, re-open the share fd */
	status = ceph_reopen_func(obj_hdl, openflags, fsal_fd);

	if (FSAL_IS_ERROR(status)) {
		LogDebug(COMPONENT_FSAL, "ceph_reopen_func returned %s",
			 fsal_err_txt(status));
		goto exit;
	}

	/* Inserts to fd_lru only if open succeeds */
	if (old_openflags == FSAL_O_CLOSED) {
		/* This is actually an open, need to increment
		 * appropriate counter and insert into LRU.
		 */
		insert_fd_lru(fsal_fd);
	} else {
		/* Bump up the FD in fd_lru as it was already in fd lru. */
		bump_fd_lru(fsal_fd);
	}

	if (createmode >= FSAL_EXCLUSIVE || (truncated && attrs_out)) {
		/* NOTE: won't come in here when called from ceph_reopen2...
		 *       truncated might be set, but attrs_out will be NULL.
		 */

		/* Refresh the attributes */
		struct ceph_statx stx;

		cmount = ceph_fsal_get_cmount(export, myself);
		int retval = fsal_ceph_ll_getattr(cmount, myself->i, &stx,
						  !!attrs_out, &op_ctx->creds);

		if (retval == 0) {
			LogFullDebug(COMPONENT_FSAL, "New size = %" PRIx64,
				     stx.stx_size);
		} else {
			/* Because we have an inode ref, we never
			 * get EBADF like other FSALs might see.
			 */
			status = ceph2fsal_error(retval);
		}

		/* Now check verifier for exclusive */
		if (!FSAL_IS_ERROR(status) && createmode >= FSAL_EXCLUSIVE &&
		    !ceph_check_verifier_stat(&stx, verifier)) {
			/* Verifier didn't match, return EEXIST */
			status = posix2fsal_status(EEXIST);
		}

		if (attrs_out) {
			/* Save out new attributes */
			ceph2fsal_attributes(&stx, attrs_out);
		}
	} else if (attrs_out && attrs_out->request_mask & ATTR_RDATTR_ERR) {
		attrs_out->valid_mask = ATTR_RDATTR_ERR;
	}

	if (FSAL_IS_ERROR(status)) {
		if (old_openflags == FSAL_O_CLOSED) {
			/* Now that we have decided to close this FD,
			 * let's clean it off from fd_lru and
			 * ensure counters are decremented.
			 */
			remove_fd_lru(fsal_fd);
		}
		/* Close fd */
		(void)ceph_close_my_fd(my_fd);
	}

exit:

	if (state != NULL) {
		if (!FSAL_IS_ERROR(status)) {
			/* Success, establish the new share. */
			update_share_counters(&myself->share, old_openflags,
					      openflags);
		}

		/* Release obj_lock. */
		PTHREAD_RWLOCK_unlock(&obj_hdl->obj_lock);
	}

	/* Indicate we are done with fd work and signal any waiters. */
	fsal_complete_fd_work(fsal_fd);

	return status;
}

/**
 * @brief Open a file descriptor for read or write and possibly create
 *
 * This function opens a file for read or write, possibly creating it.
 * If the caller is passing a state, it must hold the state_lock
 * exclusive.
 *
 * state can be NULL which indicates a stateless open (such as via the
 * NFS v3 CREATE operation), in which case the FSAL must assure protection
 * of any resources. If the file is being created, such protection is
 * simple since no one else will have access to the object yet, however,
 * in the case of an exclusive create, the common resources may still need
 * protection.
 *
 * If Name is NULL, obj_hdl is the file itself, otherwise obj_hdl is the
 * parent directory.
 *
 * On an exclusive create, the upper layer may know the object handle
 * already, so it MAY call with name == NULL. In this case, the caller
 * expects just to check the verifier.
 *
 * On a call with an existing object handle for an UNCHECKED create,
 * we can set the size to 0.
 *
 * If attributes are not set on create, the FSAL will set some minimal
 * attributes (for example, mode might be set to 0600).
 *
 * If an open by name succeeds and did not result in Ganesha creating a file,
 * the caller will need to do a subsequent permission check to confirm the
 * open. This is because the permission attributes were not available
 * beforehand.
 *
 * @param[in]     obj_hdl               File to open or parent directory
 * @param[in,out] state                 state_t to use for this operation
 * @param[in]     openflags             Mode for open
 * @param[in]     createmode            Mode for create
 * @param[in]     name                  Name for file if being created or opened
 * @param[in]     attrib_set            Attributes to set on created file
 * @param[in]     verifier              Verifier to use for exclusive create
 * @param[in,out] new_obj               Newly created object
 * @param[in,out] caller_perm_check     The caller must do a permission check
 * @param[in,out] parent_pre_attrs_out  Optional attributes for parent dir
 *                                      before the operation. Should be atomic.
 * @param[in,out] parent_post_attrs_out Optional attributes for parent dir
 *                                      after the operation. Should be atomic.
 *
 * @return FSAL status.
 */

static fsal_status_t
ceph_fsal_open2(struct fsal_obj_handle *obj_hdl, struct state_t *state,
		fsal_openflags_t openflags, enum fsal_create_mode createmode,
		const char *name, struct fsal_attrlist *attrib_set,
		fsal_verifier_t verifier, struct fsal_obj_handle **new_obj,
		struct fsal_attrlist *attrs_out, bool *caller_perm_check,
		struct fsal_attrlist *parent_pre_attrs_out,
		struct fsal_attrlist *parent_post_attrs_out)
{
	int posix_flags = 0;
	int retval = 0;
	mode_t unix_mode = 0;
	fsal_status_t status = { 0, 0 };
	struct ceph_fd *my_fd = NULL;
	struct ceph_handle *myself, *hdl = NULL;
	struct ceph_statx stx;
	struct ceph_mount *cm, *cmPrt;
	struct ceph_mount_info *cmount;
	/* place-holder for userid & key - ceph client pool */
	char *user_id, *key;
	uint32_t idx;
	struct ceph_handle *file;
	char hash_str[1024] = { 0 };
	vinodeno_t vi;
	bool created = false;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	struct Inode *i = NULL;
	struct Inode *idir = NULL;
	Fh *fd;

	LogAttrlist(COMPONENT_FSAL, NIV_FULL_DEBUG, "attrs ", attrib_set,
		    false);

	if (state != NULL)
		my_fd = &container_of(state, struct ceph_state_fd, state)
				 ->ceph_fd;

	myself = container_of(obj_hdl, struct ceph_handle, handle);

	fsal2posix_openflags(openflags, &posix_flags);

	if (createmode >= FSAL_EXCLUSIVE) {
		/* Now fixup attrs for verifier if exclusive create */
		set_common_verifier(attrib_set, verifier, false);
	}

	if (name == NULL) {
		status = ceph_open2_by_handle(obj_hdl, state, openflags,
					      createmode, verifier, attrs_out);

		*caller_perm_check = FSAL_IS_SUCCESS(status);
		return status;
	}

	/* In this path where we are opening by name, we can't check share
	 * reservation yet since we don't have an object_handle yet. If we
	 * indeed create the object handle (there is no race with another
	 * open by name), then there CAN NOT be a share conflict, otherwise
	 * the share conflict will be resolved when the object handles are
	 * merged.
	 */

	if (createmode == FSAL_NO_CREATE) {
		/* Non creation case, libcephfs doesn't have open by name so we
		 * have to do a lookup and then handle as an open by handle.
		 */
		struct fsal_obj_handle *temp = NULL;

		/* We don't have open by name... */
		status = obj_hdl->obj_ops->lookup(obj_hdl, name, &temp, NULL);

		if (FSAL_IS_ERROR(status)) {
			LogFullDebug(COMPONENT_FSAL, "lookup returned %s",
				     fsal_err_txt(status));
			return status;
		}

		if (temp->type != REGULAR_FILE) {
			if (temp->type == DIRECTORY) {
				/* Trying to open2 a directory */
				status = fsalstat(ERR_FSAL_ISDIR, 0);
			} else {
				/* Trying to open2 any other non-regular file */
				status = fsalstat(ERR_FSAL_SYMLINK, 0);
			}

			/* Release the object we found by lookup. */
			temp->obj_ops->release(temp);
			LogFullDebug(COMPONENT_FSAL, "open2 returning %s",
				     fsal_err_txt(status));
			return status;
		}

		/* Now call ourselves without name and attributes to open. */
		status = obj_hdl->obj_ops->open2(
			temp, state, openflags, FSAL_NO_CREATE, NULL, NULL,
			verifier, new_obj, attrs_out, caller_perm_check,
			parent_pre_attrs_out, parent_post_attrs_out);

		if (FSAL_IS_ERROR(status)) {
			/* Release the object we found by lookup. */
			temp->obj_ops->release(temp);
			LogFullDebug(COMPONENT_FSAL, "open returned %s",
				     fsal_err_txt(status));
		}

		GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_opened, TRACE_DEBUG,
				    "Opened. name: {}, handle: {}, ino: {}",
				    TP_STR(name), *new_obj, stx.stx_ino);

		return status;
	}

	/* Now add in O_CREAT and O_EXCL.
	 * Even with FSAL_UNGUARDED we try exclusive create first so
	 * we can safely set attributes.
	 */
	if (createmode != FSAL_NO_CREATE) {
		/* Now add in O_CREAT and O_EXCL. */
		posix_flags |= O_CREAT;

		/* And if we are at least FSAL_GUARDED, do an O_EXCL create. */
		if (createmode >= FSAL_GUARDED)
			posix_flags |= O_EXCL;

		/* Fetch the mode attribute to use in the openat system call. */
		unix_mode = fsal2unix_mode(attrib_set->mode) &
			    ~op_ctx->fsal_export->exp_ops.fs_umask(
				    op_ctx->fsal_export);

#ifdef CEPHFS_POSIX_ACL
		/* If the parent directory has a default POSIX ACL, CephFS
		 * intersects the inherited permissions (and mask) with the
		 * group/other bits of the create mode.  A restrictive mode
		 * (e.g. 0644 from umask 022) would therefore strip write
		 * permission from the inherited ACL entries.  Use 0666 and
		 * let the default ACL determine the final permissions.
		 */
		{
			acl_t def_acl = NULL;
			int acl_rc;

			acl_rc = ceph_get_posix_acl(export, myself,
						    ACL_EA_DEFAULT, &def_acl);
			if (acl_rc >= 0 && def_acl != NULL) {
				unix_mode = 0666;
				acl_free((void *)def_acl);
			}
		}
#endif /* CEPHFS_POSIX_ACL */

		/* Don't set the mode if we later set the attributes */
		FSAL_UNSET_MASK(attrib_set->valid_mask, ATTR_MODE);
	}

	if (createmode == FSAL_UNCHECKED && (attrib_set->valid_mask != 0)) {
		/* If we have FSAL_UNCHECKED and want to set more attributes
		 * than the mode, we attempt an O_EXCL create first, if that
		 * succeeds, then we will be allowed to set the additional
		 * attributes, otherwise, we don't know we created the file
		 * and this can NOT set the attributes.
		 */
		posix_flags |= O_EXCL;
	}

	/*
	 * For all calls using parent handle we need to use parent cmount.
	 * If file that is being created falls in same cmount then we can use
	 * the same parent cmount, otherwise we need to calculate cmount for child.
	 * and open a copy of parent inode in the child cmount and create file using
	 * the new parent inode copy.
	 */
	if (CephFSM.clnts_per_pool > 1 && CephFSM.multi_mnts_perexp) {
		if (!ceph_client_pool_lookup(export->fs_name,
					     myself->ceph_clnt_num, &user_id,
					     &key) ||
		    user_id == NULL || key == NULL) {
			LogCrit(COMPONENT_FSAL,
				"No CEPH_USERS credentials for open2 parent %s (clnt %u)",
				name, myself->ceph_clnt_num);
			return fsalstat(ERR_FSAL_SERVERFAULT, 0);
		}
		cmPrt = ceph_fsal_cmount_lookup(export, user_id, key);
		if (cmPrt == NULL)
			cmPrt = ceph_fsal_cmount_create(export, user_id, key);
		if (cmPrt == NULL) {
			LogCrit(COMPONENT_FSAL,
				"Failed to resolve parent cmount for open2 %s (clnt %u)",
				name, myself->ceph_clnt_num);
			return fsalstat(ERR_FSAL_SERVERFAULT, 0);
		}
		cmount = cmPrt->cmount;
		idir = myself->i;

		sprintf(hash_str, "%u %s\n",
			(unsigned int)myself->ceph_clnt_num, name);
		idx = fsal_hash_string_to_bucket(hash_str,
						 CephFSM.clnts_per_pool);

		if (idx != myself->ceph_clnt_num) {
			if (!ceph_client_pool_lookup(export->fs_name, idx,
						     &user_id, &key) ||
			    user_id == NULL || key == NULL) {
				LogCrit(COMPONENT_FSAL,
					"No CEPH_USERS credentials for open2 %s (clnt %u)",
					name, idx);
				return fsalstat(ERR_FSAL_SERVERFAULT, 0);
			}
			cm = ceph_fsal_cmount_lookup(export, user_id, key);
			if (cm == NULL)
				cm = ceph_fsal_cmount_create(export, user_id,
							     key);
			if (cm == NULL) {
				LogCrit(COMPONENT_FSAL,
					"Failed to create child cmount for open2 %s (clnt %u)",
					name, idx);
				return fsalstat(ERR_FSAL_SERVERFAULT, 0);
			}

			vi.ino.val = myself->key.hhdl.chk_ino;
			vi.snapid.val = myself->key.hhdl.chk_snap;

			retval = ceph_ll_lookup_vino(cm->cmount, vi, &idir);
			if (retval < 0)
				return ceph2fsal_error(retval);
			cmount = cm->cmount;
		}
	} else {
		cmount = export->cmount;
		idir = myself->i;
	}

	retval = fsal_ceph_ll_create(cmount, idir, name, unix_mode, posix_flags,
				     &i, &fd, &stx, !!attrs_out,
				     &op_ctx->creds);

	if (retval < 0) {
		LogFullDebug(COMPONENT_FSAL, "Create %s failed with %s", name,
			     strerror(-retval));
	}

	if (retval == -EEXIST && createmode == FSAL_UNCHECKED) {
		/* We tried to create O_EXCL to set attributes and failed.
		 * Remove O_EXCL and retry, also remember not to set attributes.
		 * We still try O_CREAT again just in case file disappears out
		 * from under us.
		 *
		 * Note that because we have dropped O_EXCL, later on we will
		 * not assume we created the file, and thus will not set
		 * additional attributes. We don't need to separately track
		 * the condition of not wanting to set attributes.
		 */
		posix_flags &= ~O_EXCL;
		retval = fsal_ceph_ll_create(cmount, idir, name, unix_mode,
					     posix_flags, &i, &fd, &stx,
					     !!attrs_out, &op_ctx->creds);
		if (retval < 0) {
			LogFullDebug(COMPONENT_FSAL,
				     "Non-exclusive Create %s failed with %s",
				     name, strerror(-retval));
		}
	}

	if (retval < 0) {
		return ceph2fsal_error(retval);
	}

	/* Check if the opened file is not a regular file. */
	if (posix2fsal_type(stx.stx_mode) == DIRECTORY) {
		/* Trying to open2 a directory */
		status = fsalstat(ERR_FSAL_ISDIR, 0);
		goto fileerr;
	}

	if (posix2fsal_type(stx.stx_mode) != REGULAR_FILE) {
		/* Trying to open2 any other non-regular file */
		status = fsalstat(ERR_FSAL_SYMLINK, 0);
		goto fileerr;
	}

	/* Remember if we were responsible for creating the file.
	 * Note that in an UNCHECKED retry we MIGHT have re-created the
	 * file and won't remember that. Oh well, so in that rare case we
	 * leak a partially created file if we have a subsequent error in here.
	 */
	created = (posix_flags & O_EXCL) != 0;

	/** @todo FSF: Note that the current implementation of ceph_ll_create
	 *             does not accept an alt groups list, so it is possible
	 *             a create (including an UNCHECKED create on an already
	 *             existing file) would fail because the directory or
	 *             file was owned by a group other than the primary group.
	 *             Conversely, it could also succeed when it should have
	 *             failed if other is granted more permission than
	 *             one of the alt groups).
	 */

	/* Since we did the ceph_ll_create using the caller's credentials,
	 * we don't need to do an additional permission check.
	 */
	*caller_perm_check = false;

	construct_handle(&stx, i, export, &hdl);

	if (CephFSM.clnts_per_pool > 1 && CephFSM.multi_mnts_perexp) {
		file = container_of(&hdl->handle, struct ceph_handle, handle);
		file->ceph_clnt_num = idx;
	}

	/* If we didn't have a state above, use the global fd. At this point,
	 * since we just created the global fd, no one else can have a
	 * reference to it, and thus we can mamnipulate unlocked which is
	 * handy since we can then call setattr2 which WILL take the lock
	 * without a double locking deadlock.
	 */
	if (my_fd == NULL) {
		LogFullDebug(COMPONENT_FSAL, "Using global fd");
		my_fd = &hdl->fd;
		/* Need to LRU track global fd including incrementing
		 * fsal_fd_global_counter.
		 */
		insert_fd_lru(&my_fd->fsal_fd);
	}

	my_fd->fd = fd;
	my_fd->fsal_fd.openflags = FSAL_O_NFS_FLAGS(openflags);

	*new_obj = &hdl->handle;

	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_created, TRACE_DEBUG,
			    "Created. name: {}, handle: {}, ino: {}",
			    TP_STR(name), *new_obj, stx.stx_ino);

	if (created && attrib_set->valid_mask != 0) {
		/* Set attributes using our newly opened file descriptor as the
		 * share_fd if there are any left to set (mode and truncate
		 * have already been handled).
		 *
		 * Note that we only set the attributes if we were responsible
		 * for creating the file and we have attributes to set.
		 */
		op_ctx->fsal_private = CEPH_SETXATTR_AS_ROOT;
		status = (*new_obj)->obj_ops->setattr2(*new_obj, false, state,
						       attrib_set);
		op_ctx->fsal_private = NULL;

		if (FSAL_IS_ERROR(status))
			goto fileerr;

		if (attrs_out != NULL) {
			status = (*new_obj)->obj_ops->getattrs(*new_obj,
							       attrs_out);
			if (FSAL_IS_ERROR(status) &&
			    (attrs_out->request_mask & ATTR_RDATTR_ERR) == 0) {
				/* Get attributes failed and caller expected
				 * to get the attributes. Otherwise continue
				 * with attrs_out indicating ATTR_RDATTR_ERR.
				 */
				goto fileerr;
			}
		}
	} else if (attrs_out != NULL) {
		/* Since we haven't set any attributes other than what was set
		 * on create (if we even created), just use the stat results
		 * we used to create the fsal_obj_handle.
		 */
		ceph2fsal_attributes(&stx, attrs_out);
	}

	if (state != NULL) {
		/* Prepare to take the share reservation, but only if we are
		 * called with a valid state (if state is NULL the caller is
		 * a stateless create such as NFS v3 CREATE).
		 */

		/* Take the share reservation now by updating the counters. */
		update_share_counters_locked(&hdl->handle, &hdl->share,
					     FSAL_O_CLOSED, openflags);
	}

	return fsalstat(ERR_FSAL_NO_ERROR, 0);

fileerr:

	/* Close the file we just opened. */
	if (my_fd)
		(void)ceph_close_my_fd(my_fd);

	/* Release the handle we just allocated. */
	if (*new_obj) {
		(*new_obj)->obj_ops->release(*new_obj);
		*new_obj = NULL;
	}

	if (created) {
		/* Remove the file we just created */
		fsal_ceph_ll_unlink(cmount, myself->i, name, &op_ctx->creds);
	}

	return status;
}

/**
 * @brief Return open status of a state.
 *
 * This function returns open flags representing the current open
 * status for a state. The st_lock must be held.
 *
 * @param[in] obj_hdl     File on which to operate
 * @param[in] state       File state to interrogate
 *
 * @retval Flags representing current open status
 */

static fsal_openflags_t ceph_fsal_status2(struct fsal_obj_handle *obj_hdl,
					  struct state_t *state)
{
	struct ceph_fd *my_fd = &((struct ceph_state_fd *)state)->ceph_fd;

	return my_fd->fsal_fd.openflags;
}

/**
 * @brief Re-open a file that may be already opened
 *
 * This function supports changing the access mode of a share reservation and
 * thus should only be called with a share state. The st_lock must be held.
 *
 * This MAY be used to open a file the first time if there is no need for
 * open by name or create semantics.
 *
 * @param[in] obj_hdl     File on which to operate
 * @param[in] state       state_t to use for this operation
 * @param[in] openflags   Mode for re-open
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_reopen2(struct fsal_obj_handle *obj_hdl,
				       struct state_t *state,
				       fsal_openflags_t openflags)
{
	fsal_status_t status;
	struct user_cred root_creds = {};
	struct user_cred saved_creds = op_ctx->creds;

	/* Ultimately fsal_ceph_ll_open will have to be called using root
	 * creds. See github issue #577.
	 */
	op_ctx->creds = root_creds;

	status = ceph_open2_by_handle(obj_hdl, state, openflags, FSAL_NO_CREATE,
				      NULL, NULL);

	/* Restore the creds. */
	op_ctx->creds = saved_creds;

	return status;
}

/** Release a Ganesha-allocated staging buffer (copy path). */
static void ceph_staging_iov_release(void *release_data)
{
	gsh_free(release_data, MEM_COMP_IO_BUFFER);
}

#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
struct ceph_fsal_cb_info {
	struct fsal_io_arg *arg;
	struct gsh_export *exp;
	struct fsal_export *fsal_export;
	struct ceph_ll_io_info io_info;
	struct ceph_fd *my_fd;
	struct fsal_obj_handle *obj_hdl;
	fsal_async_cb done_cb;
	void *caller_arg;
	struct ceph_fd temp_fd;
	bool async;
#ifdef USE_FSAL_CEPH_FS_ZEROCOPY_IO
	bool zerocopy;
	struct ceph_io_completion zc_comp;
	fsal_status_t zc_status;
	int64_t zc_result;
#endif
	/* FSALSTATS: e2e latency from nonblocking submit to first callback */
	struct timespec stat_start;
	bool stat_timing;
};

#ifdef USE_FSAL_CEPH_FS_ZEROCOPY_IO
/** Holds ceph_bufferlist + iovec until ntirpc finishes send. */
struct ceph_zc_release {
	ceph_bufferlist *bl;
	struct iovec *iov;
};

static void ceph_zc_iov_release(void *release_data)
{
	struct ceph_zc_release *rel = release_data;

	if (rel == NULL)
		return;
	if (rel->bl != NULL)
		ceph_bufferlist_put(rel->bl);
	gsh_free(rel->iov, MEM_COMP_IO_BUFFER);
	gsh_free(rel, MEM_COMP_FSAL);
}

#ifdef USE_FSAL_CEPH_FS_ALLOC_IO
void ceph_write_bl_release(void *cookie)
{
	if (cookie != NULL)
		ceph_bufferlist_put(cookie);
}

static bool ceph_xdr_payload_alloc(void *ctx, u_int data_len,
				   struct iovec **iov_out, int *iovcnt_out,
				   void **cookie_out,
				   void (**release_out)(void *cookie))
{
	ceph_bufferlist *bl;
	struct iovec *iov;
	int n;
	size_t cap = 0;
	int i;

	(void)ctx;
	if (data_len == 0 || iov_out == NULL || iovcnt_out == NULL ||
	    cookie_out == NULL || release_out == NULL)
		return false;

	bl = ceph_bufferlist_alloc(data_len);
	if (bl == NULL)
		return false;

	iov = gsh_calloc(IOV_MAX, sizeof(*iov), MEM_COMP_IO_BUFFER);
	n = ceph_bufferlist_to_iovec(bl, iov, IOV_MAX);
	if (n <= 0) {
		ceph_bufferlist_put(bl);
		gsh_free(iov, MEM_COMP_IO_BUFFER);
		return false;
	}

	for (i = 0; i < n; i++)
		cap += iov[i].iov_len;
	if (cap < data_len) {
		ceph_bufferlist_put(bl);
		gsh_free(iov, MEM_COMP_IO_BUFFER);
		return false;
	}

	*iov_out = iov;
	*iovcnt_out = n;
	*cookie_out = bl;
	*release_out = ceph_write_bl_release;
	return true;
}

void ceph_write_payload_setup(XDR *xdrs, SVCXPRT *xprt)
{
	if (!CephFSM.zerocopy ||
	    !CephFSM.fsal.fs_info.allocate_own_write_buffer)
		return;

	/*
	 * xdrs == NULL: accept-time xprt-only setup (enable defer before any
	 * recv). Defer must not be turned on mid-request after EPOLLIN was
	 * already rearmed — that races a concurrent recv into body_remain
	 * and can hang the worker in blocking drain.
	 */
	if (xdrs != NULL)
		xdr_ioq_set_payload_alloc(xdrs, ceph_xdr_payload_alloc, NULL);
	if (xprt != NULL)
		svc_vc_set_payload_defer(xprt, true, 0);
}
#endif /* USE_FSAL_CEPH_FS_ALLOC_IO */

/**
 * @brief Complete a zero-copy read after Ceph callback or CLOSEFD resume
 *
 * @param[in] cbi     Callback info (freed before return except CLOSEFD hold)
 * @param[in] status  FSAL status already computed for this completion
 * @param[in] result  Byte count or negative errno from Ceph
 * @param[in] resume  True when re-entering after FSAL_CLOSEFD
 */
static void ceph_zc_read_complete(struct ceph_fsal_cb_info *cbi,
				  fsal_status_t status, int64_t result,
				  bool resume)
{
	struct fsal_io_arg *read_arg = cbi->arg;
	fsal_status_t status2;
	struct fsal_obj_handle *obj_hdl = cbi->obj_hdl;
	struct ceph_handle *myself =
		container_of(cbi->obj_hdl, struct ceph_handle, handle);
	struct req_op_context ctx;

	get_gsh_export_ref(cbi->exp);
	init_op_context_simple(&ctx, cbi->exp, cbi->fsal_export);

	if (resume) {
		assert(read_arg->fsal_resume == FSAL_CLOSEFD);
		read_arg->fsal_resume = FSAL_NORESUME;
		goto do_resume;
	}

	if (cbi->async && cbi->my_fd->fsal_fd.close_on_complete) {
		/* Ask to resume so close runs off the Ceph callback thread. */
		read_arg->fsal_resume = FSAL_CLOSEFD;
		cbi->zc_status = status;
		cbi->zc_result = result;
		cbi->done_cb(obj_hdl, status, read_arg, cbi->caller_arg);
		release_op_context();
		return;
	}

do_resume:
	status2 = fsal_complete_io(obj_hdl, &cbi->my_fd->fsal_fd);

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (read_arg->state == NULL) {
		update_share_counters_locked(obj_hdl, &myself->share,
					     FSAL_O_READ, FSAL_O_CLOSED);
	}

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_read, TRACE_DEBUG,
				   "Read. fileid: {}, result: {}",
				   obj_hdl->fileid, result);

	cbi->done_cb(obj_hdl, status, read_arg, cbi->caller_arg);

	release_op_context();

	gsh_free(cbi, MEM_COMP_FSAL);
}

static void ceph_zc_read_cb(int64_t result, ceph_bufferlist *data, void *priv)
{
	struct ceph_fsal_cb_info *cbi = priv;
	struct fsal_io_arg *read_arg = cbi->arg;
	fsal_status_t status = { 0, 0 };

	/* Record e2e FSAL READ latency once. */
	if (cbi->stat_timing) {
		ceph_fsal_stat_finish(CEPH_STAT_READ, &cbi->stat_start, true);
		cbi->stat_timing = false;
	}

	if (result < 0) {
		status = ceph2fsal_error(result);
		LogFullDebug(COMPONENT_FSAL, "ZC Read returned %s",
			     msg_fsal_err(status.major));
		if (data != NULL)
			ceph_bufferlist_put(data);
	} else {
		read_arg->io_amount = result;
		if (result == 0)
			read_arg->end_of_file = true;

		LogFullDebug(COMPONENT_FSAL, "ZC Read returned %" PRIu64,
			     result);

		if (data != NULL) {
			struct iovec *iov;
			struct ceph_zc_release *rel;
			int niov;
			int max_iov = IOV_MAX;

			iov = gsh_calloc(max_iov, sizeof(*iov),
					 MEM_COMP_IO_BUFFER);
			niov = ceph_bufferlist_to_iovec(data, iov, max_iov);
			if (niov < 0) {
				status = ceph2fsal_error(niov);
				ceph_bufferlist_put(data);
				gsh_free(iov, MEM_COMP_IO_BUFFER);
			} else if (niov == 0) {
				ceph_bufferlist_put(data);
				gsh_free(iov, MEM_COMP_IO_BUFFER);
			} else {
				rel = gsh_calloc(1, sizeof(*rel),
						 MEM_COMP_FSAL);
				rel->bl = data;
				rel->iov = iov;
				read_arg->iov = iov;
				read_arg->iov_count = niov;
				read_arg->iov_release = ceph_zc_iov_release;
				read_arg->release_data = rel;
			}
		}
	}

	ceph_zc_read_complete(cbi, status, result, false);
}

/**
 * @brief Complete a zero-copy write after Ceph callback or CLOSEFD resume
 */
static void ceph_zc_write_complete(struct ceph_fsal_cb_info *cbi,
				   fsal_status_t status, int64_t result,
				   bool resume)
{
	struct fsal_io_arg *write_arg = cbi->arg;
	fsal_status_t status2;
	struct fsal_obj_handle *obj_hdl = cbi->obj_hdl;
	struct ceph_handle *myself =
		container_of(cbi->obj_hdl, struct ceph_handle, handle);
	struct req_op_context ctx;

	get_gsh_export_ref(cbi->exp);
	init_op_context_simple(&ctx, cbi->exp, cbi->fsal_export);

	if (resume) {
		assert(write_arg->fsal_resume == FSAL_CLOSEFD);
		write_arg->fsal_resume = FSAL_NORESUME;
		goto do_resume;
	}

	if (cbi->my_fd->fsal_fd.close_on_complete) {
		write_arg->fsal_resume = FSAL_CLOSEFD;
		cbi->zc_status = status;
		cbi->zc_result = result;
		cbi->done_cb(obj_hdl, status, write_arg, cbi->caller_arg);
		release_op_context();
		return;
	}

do_resume:
	status2 = fsal_complete_io(obj_hdl, &cbi->my_fd->fsal_fd);

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (write_arg->state == NULL) {
		update_share_counters_locked(obj_hdl, &myself->share,
					     FSAL_O_WRITE, FSAL_O_CLOSED);
	}

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_write, TRACE_DEBUG,
				   "Write. fileid: {}, result: {}",
				   obj_hdl->fileid, result);

	cbi->done_cb(obj_hdl, status, write_arg, cbi->caller_arg);

	release_op_context();

	gsh_free(cbi, MEM_COMP_FSAL);
}

static void ceph_zc_write_cb(int64_t result, ceph_bufferlist *data, void *priv)
{
	struct ceph_fsal_cb_info *cbi = priv;
	struct fsal_io_arg *write_arg = cbi->arg;
	fsal_status_t status = { 0, 0 };

	/* data is always NULL: write consumes the bufferlist at submit. */
	(void)data;

	if (cbi->stat_timing) {
		ceph_fsal_stat_finish(CEPH_STAT_WRITE, &cbi->stat_start, true);
		cbi->stat_timing = false;
	}

	if (result < 0) {
		status = ceph2fsal_error(result);
		LogFullDebug(COMPONENT_FSAL, "ZC Write returned %s",
			     msg_fsal_err(status.major));
	} else {
		write_arg->io_amount = result;
		LogFullDebug(COMPONENT_FSAL, "ZC Write returned %" PRIu64,
			     result);
	}

	ceph_zc_write_complete(cbi, status, result, false);
}
#endif /* USE_FSAL_CEPH_FS_ZEROCOPY_IO */

void ceph_read2_cb(struct ceph_ll_io_info *cb_info)
{
	struct ceph_fsal_cb_info *cbi = cb_info->priv;
	struct fsal_io_arg *read_arg = cbi->arg;
	fsal_status_t status = { 0, 0 }, status2;
	struct fsal_obj_handle *obj_hdl = cbi->obj_hdl;
	struct ceph_handle *myself =
		container_of(cbi->obj_hdl, struct ceph_handle, handle);
	struct req_op_context ctx;

	/* Take a reference to the export for the callback. Note that while
	 * this looks unsafe, we know that the caller's request can not complete
	 * without this callback occurring, and since it can not complete, its
	 * op_context is still valid and that holds a reference to this export.
	 */
	get_gsh_export_ref(cbi->exp);

	/* Even if we might already have an op context, we are going to build
	 * a simple one from information in the cbu. The export was already
	 * refcounted and the release_op_context() at the end will release
	 * that refcount.
	 */
	init_op_context_simple(&ctx, cbi->exp, cbi->fsal_export);

	if (read_arg->fsal_resume) {
		assert(read_arg->fsal_resume == FSAL_CLOSEFD);
		read_arg->fsal_resume = FSAL_NORESUME;
		goto resume;
	}

	/* Check result of operation */
	if (cb_info->result < 0) {
		/* An error occurred. */
		status = ceph2fsal_error(cb_info->result);
		LogFullDebug(COMPONENT_FSAL, "Read returned %s",
			     msg_fsal_err(status.major));
	} else {
		/* I/O completed. */
		read_arg->io_amount = cb_info->result;
		LogFullDebug(COMPONENT_FSAL, "Read returned %" PRIu64,
			     cb_info->result);
	}

	/* Record e2e FSAL READ latency once (not on CLOSEFD resume). */
	if (cbi->stat_timing) {
		ceph_fsal_stat_finish(CEPH_STAT_READ, &cbi->stat_start, true);
		cbi->stat_timing = false;
	}

	if (cbi->async && cbi->my_fd->fsal_fd.close_on_complete) {
		/* We need to ask to resume so we can complete I/O not on the
		 * call back thread since we have to call close.
		 */
		read_arg->fsal_resume = FSAL_CLOSEFD;
		cbi->done_cb(obj_hdl, status, read_arg, cbi->caller_arg);
		release_op_context();
		return;
	}

resume:

	status2 = fsal_complete_io(obj_hdl, &cbi->my_fd->fsal_fd);

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (read_arg->state == NULL) {
		/* We did I/O without a state so we need to release the temp
		 * share reservation acquired.
		 */

		/* Release the share reservation now by updating the counters.
		 */
		update_share_counters_locked(obj_hdl, &myself->share,
					     FSAL_O_READ, FSAL_O_CLOSED);
	}

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_read, TRACE_DEBUG,
				   "Read. fileid: {}, result: {}",
				   obj_hdl->fileid, cb_info->result);

	cbi->done_cb(obj_hdl, status, read_arg, cbi->caller_arg);

	release_op_context();

	gsh_free(cbi, MEM_COMP_FSAL);
}
#endif

/**
 * @brief Read data from a file
 *
 * This function reads data from the given file. The FSAL must be able to
 * perform the read whether a state is presented or not. This function also
 * is expected to handle properly bypassing or not share reservations.  This is
 * an (optionally) asynchronous call.  When the I/O is complete, the done
 * callback is called with the results.
 *
 * @param[in]     obj_hdl	File on which to operate
 * @param[in]     bypass	If state doesn't indicate a share reservation,
 *				bypass any deny read
 * @param[in,out] done_cb	Callback to call when I/O is done
 * @param[in,out] read_arg	Info about read, passed back in callback
 * @param[in,out] caller_arg	Opaque arg from the caller for callback
 *
 * @return Nothing; results are in callback
 */

static void ceph_fsal_read2(struct fsal_obj_handle *obj_hdl, bool bypass,
			    fsal_async_cb done_cb, struct fsal_io_arg *read_arg,
			    void *caller_arg)
{
	fsal_status_t status = { 0, 0 }, status2;
	struct ceph_fd *my_fd;
	struct fsal_fd *out_fd;
	struct ceph_handle *myself =
		container_of(obj_hdl, struct ceph_handle, handle);
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	struct ceph_mount_info *cmount;
	uint64_t offset = read_arg->offset;
#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
	struct ceph_fsal_cb_info *cbi;
	int64_t result;
#endif
	ssize_t nb_read;
	struct ceph_fd temp_fd = { FSAL_FD_INIT, NULL };
	int i;

#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
	if (read_arg->fsal_resume) {
#ifdef USE_FSAL_CEPH_FS_ZEROCOPY_IO
		struct ceph_fsal_cb_info *resume_cbi = read_arg->cbi;

		if (resume_cbi->zerocopy) {
			ceph_zc_read_complete(resume_cbi, resume_cbi->zc_status,
					      resume_cbi->zc_result, true);
			return;
		}
#endif
		ceph_read2_cb(read_arg->cbi);
		return;
	}
#endif

	cmount = ceph_fsal_get_cmount(export, myself);
	if (read_arg->info != NULL) {
		/* Currently we don't support READ_PLUS */
		done_cb(obj_hdl, fsalstat(ERR_FSAL_NOTSUPP, 0), read_arg,
			caller_arg);
		return;
	}

#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
	/* Allocate ceph call back information */
	cbi = gsh_calloc(1, sizeof(*cbi), MEM_COMP_FSAL);

	init_fsal_fd(&cbi->temp_fd.fsal_fd, FSAL_FD_TEMP, op_ctx->fsal_export);
#endif

	/* Indicate a desire to start io and get a usable file descritor */
#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
	if (CephFSM.async || CephFSM.zerocopy) {
		status = fsal_start_io(&out_fd, obj_hdl, &myself->fd.fsal_fd,
				       &cbi->temp_fd.fsal_fd, read_arg->state,
				       FSAL_O_READ, false, NULL, bypass,
				       &myself->share);
	} else {
#else
	{
#endif
		status = fsal_start_io(&out_fd, obj_hdl, &myself->fd.fsal_fd,
				       &temp_fd.fsal_fd, read_arg->state,
				       FSAL_O_READ, false, NULL, bypass,
				       &myself->share);
	}

	if (FSAL_IS_ERROR(status)) {
		LogFullDebug(COMPONENT_FSAL,
			     "fsal_start_io failed returning %s",
			     fsal_err_txt(status));
		goto exit;
	}

	my_fd = container_of(out_fd, struct ceph_fd, fsal_fd);

	read_arg->io_amount = 0;

#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
#ifdef USE_FSAL_CEPH_FS_ZEROCOPY_IO
	/*
	 * Zero-copy when configured and the caller left the buffer unallocated
	 * (allocate_own_read_buffer). Otherwise use the copy I/O path.
	 */
	if (CephFSM.zerocopy && read_arg->iov[0].iov_base == NULL) {
		uint64_t len = read_arg->io_request;

		if (len == 0)
			len = read_arg->iov[0].iov_len;

		cbi->arg = read_arg;
		cbi->exp = op_ctx->ctx_export;
		cbi->fsal_export = op_ctx->fsal_export;
		cbi->my_fd = my_fd;
		cbi->obj_hdl = obj_hdl;
		cbi->done_cb = done_cb;
		cbi->caller_arg = caller_arg;
		cbi->async = true;
		cbi->zerocopy = true;
		cbi->zc_comp.cb = ceph_zc_read_cb;
		cbi->zc_comp.priv = cbi;
		read_arg->cbi = cbi;

		LogFullDebug(COMPONENT_FSAL,
			     "Calling ceph_ll_async_read for zero-copy read");

		ceph_fsal_stat_start(&cbi->stat_start, &cbi->stat_timing);
		result = ceph_ll_async_read(cmount, my_fd->fd, offset, len,
					    &cbi->zc_comp);

		if (result < 0) {
			status = ceph2fsal_error(result);
			ceph_fsal_stat_finish(CEPH_STAT_READ, &cbi->stat_start,
					      cbi->stat_timing);
			cbi->stat_timing = false;
			goto out;
		}

		/* Completion is always asynchronous via ceph_zc_read_cb. */
		return;
	}
#endif /* USE_FSAL_CEPH_FS_ZEROCOPY_IO */

	if (!CephFSM.async)
		goto old_style;

	/*
	 * allocate_own_read_buffer may leave iov_base NULL when ZC is compiled
	 * in but not configured; allocate a staging buffer for the copy path.
	 */
	if (read_arg->iov_count == 1 && read_arg->iov[0].iov_base == NULL) {
		read_arg->iov[0].iov_base = gsh_malloc(read_arg->iov[0].iov_len,
						       MEM_COMP_IO_BUFFER);
		read_arg->iov_release = ceph_staging_iov_release;
		read_arg->release_data = read_arg->iov[0].iov_base;
	}

	cbi->io_info.callback = ceph_read2_cb;
	cbi->io_info.priv = cbi;
	cbi->io_info.fh = my_fd->fd;
	cbi->io_info.iov = read_arg->iov;
	cbi->io_info.iovcnt = read_arg->iov_count;
	cbi->io_info.off = offset;
	cbi->io_info.write = false;
	cbi->arg = read_arg;
	cbi->exp = op_ctx->ctx_export;
	cbi->fsal_export = op_ctx->fsal_export;
	cbi->my_fd = my_fd;
	cbi->obj_hdl = obj_hdl;
	cbi->done_cb = done_cb;
	cbi->caller_arg = caller_arg;
	cbi->async = CephFSM.async;
	read_arg->cbi = cbi;

	/* Note that while we are passing an export to the callback, the
	 * protocol request that drove this I/O can not complete until the
	 * callback completes, which also means that its op_context with its
	 * export reference is still valid until the callback completes.
	 */

	LogFullDebug(COMPONENT_FSAL,
		     "Calling ceph_ll_nonblocking_readv_writev for read");

	ceph_fsal_stat_start(&cbi->stat_start, &cbi->stat_timing);
	result = ceph_ll_nonblocking_readv_writev(cmount, &cbi->io_info);

	if (result < 0) {
		/* An error occurred. */
		status = ceph2fsal_error(result);
		ceph_fsal_stat_finish(CEPH_STAT_READ, &cbi->stat_start,
				      cbi->stat_timing);
		cbi->stat_timing = false;
	} else if (result == 0) {
		/* I/O will complete async; callback records FSAL READ. */
		return;
	} else {
		/* I/O actually completed... */
		read_arg->io_amount = result;
		ceph_fsal_stat_finish(CEPH_STAT_READ, &cbi->stat_start,
				      cbi->stat_timing);
		cbi->stat_timing = false;
	}

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_read, TRACE_DEBUG,
				   "Read. fileid: {}, result: {}",
				   obj_hdl->fileid, result);
	goto out;

old_style:

#endif

	/*
	 * Sync copy path: allocate if allocate_own_read_buffer left iov NULL.
	 */
	if (read_arg->iov_count == 1 && read_arg->iov[0].iov_base == NULL) {
		read_arg->iov[0].iov_base = gsh_malloc(read_arg->iov[0].iov_len,
						       MEM_COMP_IO_BUFFER);
		read_arg->iov_release = ceph_staging_iov_release;
		read_arg->release_data = read_arg->iov[0].iov_base;
	}

	for (i = 0; i < read_arg->iov_count; i++) {
		CEPH_FSAL_TIME_CALL(
			CEPH_STAT_READ,
			nb_read = ceph_ll_read(cmount, my_fd->fd, offset,
					       read_arg->iov[i].iov_len,
					       read_arg->iov[i].iov_base));

		if (nb_read == 0) {
			read_arg->end_of_file = true;
			break;
		} else if (nb_read < 0) {
			status = ceph2fsal_error(nb_read);
			goto out;
		}

		read_arg->io_amount += nb_read;
		offset += nb_read;
	}

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_read, TRACE_DEBUG,
				   "Read. fileid: {}, nb_read: {}",
				   obj_hdl->fileid, nb_read);

#if 0
	/** @todo
	 *
	 * Is this all we really need to do to support READ_PLUS? Will anyone
	 * ever get upset that we don't return holes, even for blocks of all
	 * zeroes?
	 *
	 */
	if (info != NULL) {
		info->io_content.what = NFS4_CONTENT_DATA;
		info->io_content.data.d_offset = offset + nb_read;
		info->io_content.data.d_data.data_len = nb_read;
		info->io_content.data.d_data.data_val = buffer;
	}
#endif

out:

	status2 = fsal_complete_io(obj_hdl, out_fd);

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (read_arg->state == NULL) {
		/* We did I/O without a state so we need to release the temp
		 * share reservation acquired.
		 */

		/* Release the share reservation now by updating the counters.
		 */
		update_share_counters_locked(obj_hdl, &myself->share,
					     FSAL_O_READ, FSAL_O_CLOSED);
	}

exit:

	done_cb(obj_hdl, status, read_arg, caller_arg);

#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
	destroy_fsal_fd(&cbi->temp_fd.fsal_fd);
	gsh_free(cbi, MEM_COMP_FSAL);
#endif
}

#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
void ceph_write2_cb(struct ceph_ll_io_info *cb_info)
{
	struct ceph_fsal_cb_info *cbi = cb_info->priv;
	struct fsal_io_arg *write_arg = cbi->arg;
	fsal_status_t status = { 0, 0 }, status2;
	struct fsal_obj_handle *obj_hdl = cbi->obj_hdl;
	struct ceph_handle *myself =
		container_of(cbi->obj_hdl, struct ceph_handle, handle);
	struct req_op_context ctx;

	LogFullDebug(COMPONENT_FSAL,
		     "io_correl callback write caller_arg=%p cbi=%p io_info=%p "
		     "fileid=%" PRIu64 " offset=%" PRIu64 " result=%" PRId64,
		     cbi->caller_arg, cbi, cb_info, obj_hdl->fileid,
		     write_arg->offset, (int64_t)cb_info->result);

	/* Take a reference to the export for the callback. Note that while
	 * this looks unsafe, we know that the caller's request can not complete
	 * without this callback occurring, and since it can not complete, its
	 * op_context is still valid and that holds a reference to this export.
	 */
	get_gsh_export_ref(cbi->exp);

	/* Even if we might already have an op context, we are going to build
	 * a simple one from information in the cbu. The export was already
	 * refcounted and the release_op_context() at the end will release
	 * that refcount.
	 */
	init_op_context_simple(&ctx, cbi->exp, cbi->fsal_export);

	if (write_arg->fsal_resume) {
		assert(write_arg->fsal_resume == FSAL_CLOSEFD);
		write_arg->fsal_resume = FSAL_NORESUME;
		goto resume;
	}

	/* Check result of operation */
	if (cb_info->result < 0) {
		/* An error occurred. */
		status = ceph2fsal_error(cb_info->result);
		LogFullDebug(COMPONENT_FSAL, "Write returned %s",
			     msg_fsal_err(status.major));
	} else {
		/* I/O completed. */
		write_arg->io_amount = cb_info->result;

		LogFullDebug(COMPONENT_FSAL, "Write returned %" PRIu64,
			     cb_info->result);
	}

	/* Record e2e FSAL WRITE latency once (not on CLOSEFD resume). */
	if (cbi->stat_timing) {
		ceph_fsal_stat_finish(CEPH_STAT_WRITE, &cbi->stat_start, true);
		cbi->stat_timing = false;
	}

	if (cbi->my_fd->fsal_fd.close_on_complete) {
		/* We need to ask to resume so we can complete I/O not on the
		 * call back thread since we have to call close.
		 */
		write_arg->fsal_resume = FSAL_CLOSEFD;
		cbi->done_cb(obj_hdl, status, write_arg, cbi->caller_arg);
		release_op_context();
		return;
	}

resume:

	status2 = fsal_complete_io(obj_hdl, &cbi->my_fd->fsal_fd);

	LogFullDebug(COMPONENT_FSAL,
		     "io_correl callback write fsal_complete_io caller_arg=%p "
		     "cbi=%p status=%s",
		     cbi->caller_arg, cbi, fsal_err_txt(status2));

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (write_arg->state == NULL) {
		/* We did I/O without a state so we need to release the temp
		 * share reservation acquired.
		 */

		/* Release the share reservation now by updating the counters.
		 */
		update_share_counters_locked(obj_hdl, &myself->share,
					     FSAL_O_WRITE, FSAL_O_CLOSED);
	}

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_write, TRACE_DEBUG,
				   "Write. fileid: {}, result: {}",
				   obj_hdl->fileid, cb_info->result);

	cbi->done_cb(obj_hdl, status, write_arg, cbi->caller_arg);

	release_op_context();

	gsh_free(cbi, MEM_COMP_FSAL);
}
#endif

/**
 * @brief Write data to a file
 *
 * This function writes data to a file. The FSAL must be able to
 * perform the write whether a state is presented or not. This function also
 * is expected to handle properly bypassing or not share reservations. Even
 * with bypass == true, it will enforce a mandatory (NFSv4) deny_write if
 * an appropriate state is not passed).
 *
 * The FSAL is expected to enforce sync if necessary.
 *
 * @param[in]     obj_hdl        File on which to operate
 * @param[in]     bypass         If state doesn't indicate a share reservation,
 *                               bypass any non-mandatory deny write
 * @param[in,out] done_cb	Callback to call when I/O is done
 * @param[in,out] write_arg	Info about write, passed back in callback
 * @param[in,out] caller_arg	Opaque arg from the caller for callback
 */

static void ceph_fsal_write2(struct fsal_obj_handle *obj_hdl, bool bypass,
			     fsal_async_cb done_cb,
			     struct fsal_io_arg *write_arg, void *caller_arg)
{
	fsal_status_t status = { 0, 0 }, status2;
	struct ceph_fd *my_fd;
	struct fsal_fd *out_fd;
	struct ceph_handle *myself =
		container_of(obj_hdl, struct ceph_handle, handle);
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/** The mount object used to access all Ceph methods */
	struct ceph_mount_info *cmount;
	uint64_t offset = write_arg->offset;
	ssize_t nb_written;
	struct ceph_fd temp_fd = { FSAL_FD_INIT, NULL };
	int i, retval = 0;

	cmount = ceph_fsal_get_cmount(export, myself);

#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
	struct ceph_fsal_cb_info *cbi;
	int64_t result;

	if (write_arg->fsal_resume) {
#ifdef USE_FSAL_CEPH_FS_ZEROCOPY_IO
		struct ceph_fsal_cb_info *resume_cbi = write_arg->cbi;

		if (resume_cbi->zerocopy) {
			ceph_zc_write_complete(resume_cbi,
					       resume_cbi->zc_status,
					       resume_cbi->zc_result, true);
			return;
		}
#endif
		ceph_write2_cb(write_arg->cbi);
		return;
	}

	/* Allocate ceph call back information */
	cbi = gsh_calloc(1, sizeof(*cbi), MEM_COMP_FSAL);

	init_fsal_fd(&cbi->temp_fd.fsal_fd, FSAL_FD_TEMP, op_ctx->fsal_export);
#endif

	/* Indicate a desire to start io and get a usable file descritor */
#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
	if (CephFSM.async || CephFSM.zerocopy) {
		status = fsal_start_io(&out_fd, obj_hdl, &myself->fd.fsal_fd,
				       &cbi->temp_fd.fsal_fd, write_arg->state,
				       FSAL_O_WRITE, false, NULL, bypass,
				       &myself->share);
	} else
#endif
	{
		status = fsal_start_io(&out_fd, obj_hdl, &myself->fd.fsal_fd,
				       &temp_fd.fsal_fd, write_arg->state,
				       FSAL_O_WRITE, false, NULL, bypass,
				       &myself->share);
	}

	if (FSAL_IS_ERROR(status)) {
		LogFullDebug(COMPONENT_FSAL,
			     "fsal_start_io failed returning %s",
			     fsal_err_txt(status));
		goto exit;
	}

	my_fd = container_of(out_fd, struct ceph_fd, fsal_fd);

#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
#ifdef USE_FSAL_CEPH_FS_ZEROCOPY_IO
	if (CephFSM.zerocopy) {
		ceph_bufferlist *bl = NULL;
#ifdef USE_FSAL_CEPH_FS_ALLOC_IO
		/*
		 * Phase 2: payload already in Ceph-owned pages from
		 * fill_payload. Cookie is the bufferlist; clear release so
		 * XDR_FREE / iov_release will not put after async_write
		 * consumes it.
		 */
		if (write_arg->release_data != NULL &&
		    write_arg->iov_release == ceph_write_bl_release) {
			bl = write_arg->release_data;
			write_arg->release_data = NULL;
			write_arg->iov_release = NULL;
			LogFullDebug(COMPONENT_FSAL,
				     "ZC write upper-layer alloc %d iov(s) "
				     "fileid=%" PRIu64,
				     write_arg->iov_count, obj_hdl->fileid);
		}
#endif
		if (bl == NULL) {
			/*
			 * With client_oc, ZeroCopyClient only dirties
			 * Allocated (upper-layer) bls when unencrypted.
			 * claim/wrap are Filer-only — do not fall back.
			 */
			if (CephFSM.client_oc) {
				LogWarn(COMPONENT_FSAL,
					"ZC write with client_oc requires "
					"upper-layer alloc cookie "
					"fileid=%" PRIu64,
					obj_hdl->fileid);
				status = ceph2fsal_error(-EINVAL);
				goto out;
			}
#ifdef USE_FSAL_CEPH_FS_CLAIM_IO
			struct xdr_donate_cookie *donate = NULL;
			XDR *xdrs = NULL;

			/*
			 * Filer-only fallback: donate recv UV payloads then
			 * claim_iov so XDR_DESTROY will not free them.
			 * Deleter frees the UV allocation base
			 * (not mid-slice iov_base).
			 */
			if (op_ctx != NULL && op_ctx->nfs_reqdata != NULL)
				xdrs = op_ctx->nfs_reqdata->svc.rq_xdrs;
			if (xdrs != NULL)
				donate = xdr_ioq_donate_iovs(
					xdrs, write_arg->iov,
					write_arg->iov_count);
			if (donate != NULL) {
				bl = ceph_bufferlist_claim_iov(
					write_arg->iov, write_arg->iov_count,
					xdr_ioq_donate_deleter, donate);
				if (bl == NULL) {
					xdr_ioq_donate_cancel(donate);
					status = ceph2fsal_error(-ENOMEM);
					goto out;
				}
				LogFullDebug(COMPONENT_FSAL,
					     "ZC write claim_iov donated %d "
					     "iov(s) fileid=%" PRIu64,
					     write_arg->iov_count,
					     obj_hdl->fileid);
			} else {
				bl = ceph_bufferlist_wrap_iov(
					write_arg->iov, write_arg->iov_count);
			}
#else /* !USE_FSAL_CEPH_FS_CLAIM_IO */
			bl = ceph_bufferlist_wrap_iov(write_arg->iov,
						      write_arg->iov_count);
#endif /* USE_FSAL_CEPH_FS_CLAIM_IO */
		}
		if (bl == NULL) {
			status = ceph2fsal_error(-ENOMEM);
			goto out;
		}

		cbi->arg = write_arg;
		cbi->exp = op_ctx->ctx_export;
		cbi->fsal_export = op_ctx->fsal_export;
		cbi->my_fd = my_fd;
		cbi->obj_hdl = obj_hdl;
		cbi->done_cb = done_cb;
		cbi->caller_arg = caller_arg;
		cbi->async = true;
		cbi->zerocopy = true;
		cbi->zc_comp.cb = ceph_zc_write_cb;
		cbi->zc_comp.priv = cbi;
		write_arg->cbi = cbi;

		LogFullDebug(COMPONENT_FSAL,
			     "Calling ceph_ll_async_write for zero-copy write "
			     "fileid=%" PRIu64 " offset=%" PRIu64 " fsync=%d",
			     obj_hdl->fileid, offset, write_arg->fsal_stable);

		ceph_fsal_stat_start(&cbi->stat_start, &cbi->stat_timing);
		/*
		 * ceph_ll_async_write consumes bl on entry (even if submit
		 * returns an error). Do not put after this call. On claim path
		 * that also means do not donate_cancel — Ceph will run the
		 * deleter when it destroys the consumed bl.
		 */
		{
			int zc_flags = 0;

			if (write_arg->fsal_stable)
				zc_flags |= CEPH_LL_WRITE_FSYNC;
			result = ceph_ll_async_write(cmount, my_fd->fd, offset,
						     bl, zc_flags,
						     &cbi->zc_comp);
		}

		if (result < 0) {
			status = ceph2fsal_error(result);
			ceph_fsal_stat_finish(CEPH_STAT_WRITE, &cbi->stat_start,
					      cbi->stat_timing);
			cbi->stat_timing = false;
			goto out;
		}

		/* Completion is always asynchronous via ceph_zc_write_cb. */
		return;
	}
#endif /* USE_FSAL_CEPH_FS_ZEROCOPY_IO */

	if (!CephFSM.async)
		goto old_style;

	cbi->io_info.callback = ceph_write2_cb;
	cbi->io_info.priv = cbi;
	cbi->io_info.fh = my_fd->fd;
	cbi->io_info.iov = write_arg->iov;
	cbi->io_info.iovcnt = write_arg->iov_count;
	cbi->io_info.off = offset;
	cbi->io_info.write = true;
	cbi->io_info.fsync = write_arg->fsal_stable;
	cbi->io_info.syncdataonly = false;
	cbi->arg = write_arg;
	cbi->exp = op_ctx->ctx_export;
	cbi->fsal_export = op_ctx->fsal_export;
	cbi->my_fd = my_fd;
	cbi->obj_hdl = obj_hdl;
	cbi->done_cb = done_cb;
	cbi->caller_arg = caller_arg;
	write_arg->cbi = cbi;

	/* Note that while we are passing an export to the callback, the
	 * protocol request that drove this I/O can not complete until the
	 * callback completes, which also means that its op_context with its
	 * export reference is still valid until the callback completes.
	 */

	LogFullDebug(COMPONENT_FSAL,
		     "io_correl submit write caller_arg=%p cbi=%p io_info=%p "
		     "fileid=%" PRIu64 " offset=%" PRIu64 " fsync=%d",
		     caller_arg, cbi, &cbi->io_info, obj_hdl->fileid, offset,
		     write_arg->fsal_stable);

	LogFullDebug(COMPONENT_FSAL,
		     "Calling ceph_ll_nonblocking_readv_writev for write");

	ceph_fsal_stat_start(&cbi->stat_start, &cbi->stat_timing);
	result = ceph_ll_nonblocking_readv_writev(cmount, &cbi->io_info);

	LogFullDebug(COMPONENT_FSAL,
		     "io_correl submit write returned caller_arg=%p cbi=%p "
		     "result=%" PRIi64,
		     caller_arg, cbi, result);

	if (result < 0) {
		/* An error occurred. */
		status = ceph2fsal_error(result);
		ceph_fsal_stat_finish(CEPH_STAT_WRITE, &cbi->stat_start,
				      cbi->stat_timing);
		cbi->stat_timing = false;
	} else if (result == 0) {
		/* I/O will complete async; callback records FSAL WRITE. */
		return;
	} else {
		/* I/O actually completed... */
		write_arg->io_amount = result;
		ceph_fsal_stat_finish(CEPH_STAT_WRITE, &cbi->stat_start,
				      cbi->stat_timing);
		cbi->stat_timing = false;
	}
	goto out;

old_style:
#endif
	for (i = 0; i < write_arg->iov_count; i++) {
		CEPH_FSAL_TIME_CALL(
			CEPH_STAT_WRITE,
			nb_written = ceph_ll_write(cmount, my_fd->fd, offset,
						   write_arg->iov[i].iov_len,
						   write_arg->iov[i].iov_base));

		if (nb_written == 0) {
			break;
		} else if (nb_written < 0) {
			status = ceph2fsal_error(nb_written);
			goto out;
		}

		write_arg->io_amount += nb_written;
		offset += nb_written;
	}

	if (write_arg->fsal_stable) {
		CEPH_FSAL_TIME_CALL(CEPH_STAT_FSYNC,
				    retval = ceph_ll_fsync(cmount, my_fd->fd,
							   false));

		if (retval < 0) {
			status = ceph2fsal_error(retval);
			write_arg->fsal_stable = false;
		}
	}

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_write, TRACE_DEBUG,
				   "Write. fileid: {}, nb_written: {}",
				   obj_hdl->fileid, nb_written);

out:

	status2 = fsal_complete_io(obj_hdl, out_fd);

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (write_arg->state == NULL) {
		/* We did I/O without a state so we need to release the temp
		 * share reservation acquired.
		 */

		/* Release the share reservation now by updating the counters.
		*/
		update_share_counters_locked(obj_hdl, &myself->share,
					     FSAL_O_WRITE, FSAL_O_CLOSED);
	}

exit:

	done_cb(obj_hdl, status, write_arg, caller_arg);

#if USE_FSAL_CEPH_FS_NONBLOCKING_IO
	destroy_fsal_fd(&cbi->temp_fd.fsal_fd);
	gsh_free(cbi, MEM_COMP_FSAL);
#endif
}

/**
 * @brief Commit written data
 *
 * This function flushes possibly buffered data to a file. This method
 * differs from commit due to the need to interact with share reservations
 * and the fact that the FSAL manages the state of "file descriptors". The
 * FSAL must be able to perform this operation without being passed a specific
 * state.
 *
 * @param[in] obj_hdl          File on which to operate
 * @param[in] state            state_t to use for this operation
 * @param[in] offset           Start of range to commit
 * @param[in] len              Length of range to commit
 *
 * @return FSAL status.
 */

#ifdef USE_FSAL_CEPH_LL_SYNC_INODE
static fsal_status_t ceph_fsal_commit2(struct fsal_obj_handle *obj_hdl,
				       off_t offset, size_t len)
{
	int retval;
	struct ceph_handle *myself =
		container_of(obj_hdl, struct ceph_handle, handle);
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	struct ceph_mount_info *cmount;

	/*
	 * If we have the ceph_ll_sync_inode call, then we can avoid opening
	 * altogether. Since we don't need to check share reservation, this
	 * totally avoids dealing with the obj_lock or any fsal_fd.
	 */
	cmount = ceph_fsal_get_cmount(export, myself);
	CEPH_FSAL_TIME_CALL(CEPH_STAT_FSYNC,
			    retval = ceph_ll_sync_inode(cmount, myself->i, 0));

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_commit, TRACE_DEBUG,
				   "Write. fileid: {}", obj_hdl->fileid);

	return ceph2fsal_error(retval);
}
#else
static fsal_status_t ceph_fsal_commit2(struct fsal_obj_handle *obj_hdl,
				       off_t offset, size_t len)
{
	struct ceph_handle *myself;
	fsal_status_t status, status2;
	int retval;
	struct ceph_fd temp_fd = { FSAL_FD_INIT, NULL };
	struct fsal_fd *out_fd;
	struct ceph_fd *my_fd;
	struct ceph_mount_info *cmount;
	struct user_cred saved_creds = op_ctx->creds;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);

	myself = container_of(obj_hdl, struct ceph_handle, handle);

	/* It's possible that the file has changed permissions since it was
	 * opened by the writer, so open the file with root creds here since
	 * we're just doing a fsync.
	 */
	memset(&op_ctx->creds, 0, sizeof(op_ctx->creds));

	/* Make sure file is open in appropriate mode.
	 * Do not check share reservation.
	 */
	status = fsal_start_global_io(&out_fd, obj_hdl, &myself->fd.fsal_fd,
				      &temp_fd.fsal_fd, FSAL_O_ANY, false,
				      NULL);

	/* Restore creds */
	op_ctx->creds = saved_creds;

	if (FSAL_IS_ERROR(status))
		return status;

	my_fd = container_of(out_fd, struct ceph_fd, fsal_fd);

	cmount = ceph_fsal_get_cmount(export, myself);
	CEPH_FSAL_TIME_CALL(CEPH_STAT_FSYNC,
			    retval = ceph_ll_fsync(cmount, my_fd->fd, false));

	if (retval < 0)
		status = ceph2fsal_error(retval);

	GSH_UNIQUE_AUTO_TRACEPOINT(fsal_ceph, ceph_commit, TRACE_DEBUG,
				   "Write. fileid: {}", obj_hdl->fileid);

	status2 = fsal_complete_io(obj_hdl, out_fd);

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	/* We did not do share reservation stuff... */

	return status;
}
#endif

#ifdef USE_FSAL_CEPH_SETLK
/**
 * @brief Perform a lock operation
 *
 * This function performs a lock operation (lock, unlock, test) on a
 * file. This method assumes the FSAL is able to support lock owners,
 * though it need not support asynchronous blocking locks. Passing the
 * lock state allows the FSAL to associate information with a specific
 * lock owner for each file (which may include use of a "file descriptor".
 *
 * For FSAL_VFS etc. we ignore owner, implicitly we have a lock_fd per
 * lock owner (i.e. per state).
 *
 * @param[in]  obj_hdl          File on which to operate
 * @param[in]  state            state_t to use for this operation
 * @param[in]  owner            Lock owner
 * @param[in]  lock_op          Operation to perform
 * @param[in]  request_lock     Lock to take/release/test
 * @param[out] conflicting_lock Conflicting lock
 *
 * @return FSAL status.
 */
static fsal_status_t ceph_fsal_lock_op2(struct fsal_obj_handle *obj_hdl,
					struct state_t *state, void *owner,
					fsal_lock_op_t lock_op,
					fsal_lock_param_t *request_lock,
					fsal_lock_param_t *conflicting_lock)
{
	struct flock lock_args;
	fsal_status_t status = { 0, 0 }, status2;
	int retval = 0;
	struct ceph_fd *my_fd;
	struct ceph_fd temp_fd = { FSAL_FD_INIT, NULL };
	struct fsal_fd *out_fd;
	struct ceph_handle *myself =
		container_of(obj_hdl, struct ceph_handle, handle);
	bool bypass = false;
	fsal_openflags_t openflags = FSAL_O_RDWR;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);

	LogFullDebug(COMPONENT_FSAL,
		     "Locking: op:%d type:%d start:%" PRIu64 " length:%" PRIu64
		     " ",
		     lock_op, request_lock->lock_type, request_lock->lock_start,
		     request_lock->lock_length);

	if (lock_op == FSAL_OP_LOCKT) {
		/* We may end up using global fd, don't fail on a deny mode */
		bypass = true;
		openflags = FSAL_O_ANY;
	} else if (lock_op == FSAL_OP_LOCK) {
		if (request_lock->lock_type == FSAL_LOCK_R)
			openflags = FSAL_O_READ;
		else if (request_lock->lock_type == FSAL_LOCK_W)
			openflags = FSAL_O_WRITE;
	} else if (lock_op == FSAL_OP_UNLOCK) {
		openflags = FSAL_O_ANY;
	} else {
		LogDebug(
			COMPONENT_FSAL,
			"ERROR: Lock operation requested was not TEST, READ, or WRITE.");
		return fsalstat(ERR_FSAL_NOTSUPP, 0);
	}

	if (lock_op != FSAL_OP_LOCKT && state == NULL) {
		LogCrit(COMPONENT_FSAL, "Non TEST operation with NULL state");
		return fsalstat(posix2fsal_error(EINVAL), EINVAL);
	}

	if (request_lock->lock_type == FSAL_LOCK_R) {
		lock_args.l_type = F_RDLCK;
	} else if (request_lock->lock_type == FSAL_LOCK_W) {
		lock_args.l_type = F_WRLCK;
	} else {
		LogDebug(
			COMPONENT_FSAL,
			"ERROR: The requested lock type was not read or write.");
		return fsalstat(ERR_FSAL_NOTSUPP, 0);
	}

	if (lock_op == FSAL_OP_UNLOCK)
		lock_args.l_type = F_UNLCK;

	lock_args.l_pid = 0;
	lock_args.l_len = request_lock->lock_length;
	lock_args.l_start = request_lock->lock_start;
	lock_args.l_whence = SEEK_SET;

	/* flock.l_len being signed long integer, larger lock ranges may
	 * get mapped to negative values. As per 'man 3 fcntl', posix
	 * locks can accept negative l_len values which may lead to
	 * unlocking an unintended range. Better bail out to prevent that.
	 */
	if (lock_args.l_len < 0) {
		LogCrit(COMPONENT_FSAL,
			"The requested lock length is out of range- lock_args.l_len(%ld), request_lock_length(%" PRIu64
			")",
			lock_args.l_len, request_lock->lock_length);
		return fsalstat(ERR_FSAL_BAD_RANGE, 0);
	}

	/* Indicate a desire to start io and get a usable file descritor */
	status = fsal_start_io(&out_fd, obj_hdl, &myself->fd.fsal_fd,
			       &temp_fd.fsal_fd, state, openflags, true, NULL,
			       bypass, &myself->share);

	if (FSAL_IS_ERROR(status)) {
		LogCrit(COMPONENT_FSAL, "fsal_start_io failed returning %s",
			fsal_err_txt(status));
		goto exit;
	}

	my_fd = container_of(out_fd, struct ceph_fd, fsal_fd);

	if (lock_op == FSAL_OP_LOCKT) {
		CEPH_FSAL_TIME_CALL(
			CEPH_STAT_GETLK,
			retval = ceph_ll_getlk(export->cmount, my_fd->fd,
					       &lock_args, (uint64_t)owner));
	} else {
		CEPH_FSAL_TIME_CALL(
			CEPH_STAT_SETLK,
			retval = ceph_ll_setlk(export->cmount, my_fd->fd,
					       &lock_args, (uint64_t)owner,
					       false));
	}

	if (retval < 0) {
		LogDebug(COMPONENT_FSAL, "%s returned %d %s",
			 lock_op == FSAL_OP_LOCKT ? "ceph_ll_getlk"
						  : "ceph_ll_setlk",
			 -retval, strerror(-retval));

		if (conflicting_lock != NULL) {
			int retval2;

			/* Get the conflicting lock */
			CEPH_FSAL_TIME_CALL(
				CEPH_STAT_GETLK,
				retval2 = ceph_ll_getlk(export->cmount,
							my_fd->fd, &lock_args,
							(uint64_t)owner));

			if (retval2 < 0) {
				LogCrit(COMPONENT_FSAL,
					"After failing a lock request, I couldn't even get the details of who owns the lock, error %d %s",
					-retval2, strerror(-retval2));
				goto err;
			}

			conflicting_lock->lock_length = lock_args.l_len;
			conflicting_lock->lock_start = lock_args.l_start;
			conflicting_lock->lock_type = lock_args.l_type;
		}

		goto err;
	}

	/* F_UNLCK is returned then the tested operation would be possible. */
	if (conflicting_lock != NULL) {
		if (lock_op == FSAL_OP_LOCKT && lock_args.l_type != F_UNLCK) {
			conflicting_lock->lock_length = lock_args.l_len;
			conflicting_lock->lock_start = lock_args.l_start;
			conflicting_lock->lock_type = lock_args.l_type;
		} else {
			conflicting_lock->lock_length = 0;
			conflicting_lock->lock_start = 0;
			conflicting_lock->lock_type = FSAL_NO_LOCK;
		}
	}

	/* Fall through (retval == 0) */

	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_lock, TRACE_DEBUG,
			    "Lock. fileid: {}, lock_op: {}", obj_hdl->fileid,
			    lock_op);

err:

	status2 = fsal_complete_io(obj_hdl, out_fd);

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (state == NULL) {
		/* We did I/O without a state so we need to release the temp
		 * share reservation acquired.
		 */

		/* Release the share reservation now by updating the counters.
		 */
		update_share_counters_locked(obj_hdl, &myself->share, openflags,
					     FSAL_O_CLOSED);
	}

exit:

	return ceph2fsal_error(retval);
}
#endif

#ifdef USE_FSAL_CEPH_LL_DELEGATION
/**
 * @brief Async worker to join delegation
 *
 * This function is called by the fridgethr to asynchronously acknowledge
 * a delegation recall to libcephfs. This avoids a deadlock where the
 * callback thread holds a lock that libcephfs needs.
 *
 * @param[in] ctx  The fridge thread context containing ceph_join_deleg_arg
 */
void ceph_join_deleg(struct fridgethr_context *ctx)
{
	struct ceph_join_deleg_arg *arg = ctx->arg;

	ceph_ll_delegation(arg->cmount, arg->fh, CEPH_DELEGATION_NONE,
			   ceph_deleg_cb, arg->priv);

	/* Release the export reference taken in the callback */
	put_gsh_export(arg->exp);
	gsh_free(arg, MEM_COMP_FSAL);
}

/**
 * @brief Callback for delegation recall
 *
 * This function is called by libcephfs when a delegation is recalled.
 * It queues an async job to acknowledge the recall to avoid deadlock.
 *
 * @param[in] fh    The file handle being recalled
 * @param[in] vhdl  The void pointer to the fsal_obj_handle
 */
void ceph_deleg_cb(Fh *fh, void *vhdl)
{
	fsal_status_t fsal_status;
	struct fsal_obj_handle *obj_hdl = vhdl;
	struct ceph_handle *hdl =
		container_of(obj_hdl, struct ceph_handle, handle);
	struct gsh_buffdesc key = { .addr = &hdl->key.hhdl,
				    .len = sizeof(hdl->key.hhdl) };
	struct gsh_export *exp = get_gsh_export(hdl->key.export_id);

	LogDebug(COMPONENT_FSAL,
		 "Ceph delegation callback: hdl=%p obj=%p fileid=%" PRIu64
		 " export_id=%" PRIu16,
		 hdl, obj_hdl, obj_hdl->fileid, hdl->key.export_id);

	fsal_status = up_async_delegrecall(general_fridge, hdl->up_ops, &key,
					   NULL, NULL);
	if (FSAL_IS_ERROR(fsal_status))
		LogCrit(COMPONENT_FSAL,
			"Unable to queue delegrecall for 0x%p: %s", hdl,
			fsal_err_txt(fsal_status));

	if (exp) {
		struct fsal_export *scan = exp->fsal_export;

		/* Scan the export stack to find the one matching our handle's
		 * FSAL. This ensures we get the Ceph export even if MDCACHE
		 * is on top.
		 */
		while (scan && scan->fsal != obj_hdl->fsal)
			scan = scan->sub_export;

		if (scan) {
			struct ceph_export *ceph_exp =
				container_of(scan, struct ceph_export, export);
			struct ceph_join_deleg_arg *arg =
				gsh_calloc(1, sizeof(*arg), MEM_COMP_FSAL);
			int rc;

			arg->cmount = ceph_exp->cmount;
			arg->fh = fh;
			arg->priv = vhdl;
			/* Thread takes ownership of ref */
			arg->exp = exp;

			/* Submit to fridge to avoid synchronous lock
			 * recursion.
			 */
			rc = fridgethr_submit(general_fridge, ceph_join_deleg,
					      arg);
			if (rc == 0)
				return;

			LogCrit(COMPONENT_FSAL,
				"Failed to submit async join deleg: %d", rc);
			gsh_free(arg, MEM_COMP_FSAL);
		}

		/* If we didn't submit successfully, we must put the export
		 * ref here.
		 */
		put_gsh_export(exp);
	}
}

static fsal_status_t ceph_fsal_lease_op2(struct fsal_obj_handle *obj_hdl,
					 state_t *state, void *owner,
					 fsal_deleg_t deleg)
{
	fsal_status_t status = { 0, 0 }, status2;
	int retval = EACCES;
	unsigned int cmd;
	struct ceph_fd *my_fd;
	struct ceph_fd temp_fd = { FSAL_FD_INIT, NULL };
	struct fsal_fd *out_fd;
	struct ceph_handle *myself =
		container_of(obj_hdl, struct ceph_handle, handle);
	fsal_openflags_t openflags = FSAL_O_READ;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);

	switch (deleg) {
	case FSAL_DELEG_NONE:
		openflags = FSAL_O_ANY;
		cmd = CEPH_DELEGATION_NONE;
		break;
	case FSAL_DELEG_RD:
		cmd = CEPH_DELEGATION_RD;
		break;
	case FSAL_DELEG_WR:
		openflags = FSAL_O_ANY;
		cmd = CEPH_DELEGATION_WR;
		break;
	default:
		LogCrit(COMPONENT_FSAL, "Unknown requested lease state");
		return ceph2fsal_error(-EINVAL);
	};

	/* Indicate a desire to start io and get a usable file descritor */
	status = fsal_start_io(&out_fd, obj_hdl, &myself->fd.fsal_fd,
			       &temp_fd.fsal_fd, state, openflags, false, NULL,
			       false, &myself->share);

	if (FSAL_IS_ERROR(status)) {
		LogCrit(COMPONENT_FSAL, "fsal_start_io failed returning %s",
			fsal_err_txt(status));
		return status;
	}

	my_fd = container_of(out_fd, struct ceph_fd, fsal_fd);

	/* Ask for delegations only if the delegation timeout was set
	 * successfully for this cmount instance.
	 */
	if (export->cm->cm_allow_delegations &&
	    !export->cm->cm_disallow_delegations) {
		retval = ceph_ll_delegation(export->cmount, my_fd->fd, cmd,
					    ceph_deleg_cb, obj_hdl);
	}

	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_lease, TRACE_DEBUG,
			    "Lease. fileid: {}, cmd: {}", obj_hdl->fileid, cmd);

	status2 = fsal_complete_io(obj_hdl, out_fd);

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (state == NULL) {
		/* We did I/O without a state so we need to release the temp
		 * share reservation acquired.
		 */

		/* Release the share reservation now by updating the counters.
		 */
		update_share_counters_locked(obj_hdl, &myself->share, openflags,
					     FSAL_O_CLOSED);
	}

	return ceph2fsal_error(retval);
}
#endif

/**
 * @brief Set attributes on an object
 *
 * This function sets attributes on an object.  Which attributes are
 * set is determined by attrib_set->valid_mask. The FSAL must manage bypass
 * or not of share reservations, and a state may be passed.
 *
 * @param[in] obj_hdl    File on which to operate
 * @param[in] state      state_t to use for this operation
 * @param[in] attrib_set Attributes to set
 *
 * @return FSAL status.
 */
static fsal_status_t ceph_fsal_setattr2(struct fsal_obj_handle *obj_hdl,
					bool bypass, struct state_t *state,
					struct fsal_attrlist *attrib_set)
{
	struct ceph_handle *myself =
		container_of(obj_hdl, struct ceph_handle, handle);
	fsal_status_t status = { 0, 0 };
	int rc = 0;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	/* Stat buffer */
	struct ceph_statx stx;
	/* Mask of attributes to set */
	uint32_t mask = 0;
	bool need_share = false;
	struct ceph_mount_info *cmount;

	cmount = ceph_fsal_get_cmount(export, myself);

	if (attrib_set->valid_mask & ~CEPH_SETTABLE_ATTRIBUTES) {
		LogDebug(COMPONENT_FSAL,
			 "bad mask %" PRIx64 " not settable %" PRIx64,
			 attrib_set->valid_mask,
			 attrib_set->valid_mask & ~CEPH_SETTABLE_ATTRIBUTES);
		return fsalstat(ERR_FSAL_INVAL, 0);
	}

	LogAttrlist(COMPONENT_FSAL, NIV_FULL_DEBUG, "attrs ", attrib_set,
		    false);

	/* apply umask, if mode attribute is to be changed */
	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_MODE))
		attrib_set->mode &= ~op_ctx->fsal_export->exp_ops.fs_umask(
			op_ctx->fsal_export);

#ifdef CEPHFS_POSIX_ACL
	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_ACL)) {
		status = ceph_set_acl(export, myself, false, attrib_set);
		if (FSAL_IS_ERROR(status)) {
			LogMajor(COMPONENT_FSAL, "set access acl status = %s",
				 fsal_err_txt(status));
			goto out;
		}

		if (obj_hdl->type == DIRECTORY) {
			status = ceph_set_acl(export, myself, true, attrib_set);
			if (FSAL_IS_ERROR(status)) {
				LogWarn(COMPONENT_FSAL,
					"set default acl status = %s",
					fsal_err_txt(status));
			}
		}
	}
#endif /* CEPHFS_POSIX_ACL */

	/* Test if size is being set, make sure file is regular and if so,
	 * require a read/write file descriptor.
	 */
	if (state == NULL &&
	    FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_SIZE)) {
		if (obj_hdl->type != REGULAR_FILE) {
			LogFullDebug(COMPONENT_FSAL,
				     "Setting size on non-regular file");
			return fsalstat(ERR_FSAL_INVAL, EINVAL);
		}

		/* Now check the new share and establish if OK. */
		status = check_share_conflict_and_update_locked(
			obj_hdl, &myself->share, FSAL_O_CLOSED, FSAL_O_RDWR,
			false);

		if (FSAL_IS_ERROR(status)) {
			LogFullDebug(
				COMPONENT_FSAL,
				"check_share_conflict_and_update_locked status=%s",
				fsal_err_txt(status));
			goto out;
		}

		need_share = true;
	}

	memset(&stx, 0, sizeof(stx));

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_SIZE)) {
		mask |= CEPH_SETATTR_SIZE;
		stx.stx_size = attrib_set->filesize;
		LogDebug(COMPONENT_FSAL, "setting size to %lu", stx.stx_size);
	}

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_MODE)) {
		mask |= CEPH_SETATTR_MODE;
		stx.stx_mode = fsal2unix_mode(attrib_set->mode);
	}

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_OWNER)) {
		mask |= CEPH_SETATTR_UID;
		stx.stx_uid = attrib_set->owner;
	}

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_GROUP)) {
		mask |= CEPH_SETATTR_GID;
		stx.stx_gid = attrib_set->group;
	}

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_ATIME)) {
		mask |= CEPH_SETATTR_ATIME;
		stx.stx_atime = attrib_set->atime;
	}

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_ATIME_SERVER)) {
		struct timespec timestamp;

		mask |= CEPH_SETATTR_ATIME;
#ifdef CEPH_SETATTR_ATIME_NOW
		mask |= CEPH_SETATTR_ATIME_NOW;
#endif
		rc = clock_gettime(CLOCK_REALTIME, &timestamp);
		if (rc != 0) {
			LogDebug(COMPONENT_FSAL,
				 "clock_gettime returned %s (%d)",
				 strerror(errno), errno);
			status = fsalstat(posix2fsal_error(errno), errno);
			goto out;
		}
		stx.stx_atime = timestamp;
	}

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_MTIME)) {
		mask |= CEPH_SETATTR_MTIME;
		stx.stx_mtime = attrib_set->mtime;
	}

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_MTIME_SERVER)) {
		struct timespec timestamp;

		mask |= CEPH_SETATTR_MTIME;
#ifdef CEPH_SETATTR_MTIME_NOW
		mask |= CEPH_SETATTR_MTIME_NOW;
#endif
		rc = clock_gettime(CLOCK_REALTIME, &timestamp);
		if (rc != 0) {
			LogDebug(COMPONENT_FSAL,
				 "clock_gettime returned %s (%d)",
				 strerror(errno), errno);
			status = fsalstat(posix2fsal_error(errno), errno);
			goto out;
		}
		stx.stx_mtime = timestamp;
	}

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_CTIME)) {
		mask |= CEPH_SETATTR_CTIME;
		stx.stx_ctime = attrib_set->ctime;
	}

#ifdef CEPH_SETATTR_BTIME
	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR_CREATION)) {
		mask |= CEPH_SETATTR_BTIME;
		stx.stx_btime = attrib_set->creation;
	}
#endif

	rc = fsal_ceph_ll_setattr(cmount, myself->i, &stx, mask,
				  &op_ctx->creds);

	GSH_AUTO_TRACEPOINT(fsal_ceph, ceph_setattrs, TRACE_DEBUG,
			    "Setattrs. ino: {}, size: {}, mode: {}",
			    stx.stx_ino, stx.stx_size, stx.stx_mode);

	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "setattrx returned %s (%d)",
			 strerror(-rc), -rc);
		status = ceph2fsal_error(rc);
		goto out;
	}

	if (FSAL_TEST_MASK(attrib_set->valid_mask, ATTR4_SEC_LABEL)) {
		struct user_cred creds = op_ctx->creds;

		if (op_ctx->fsal_private == CEPH_SETXATTR_AS_ROOT)
			memset(&creds, 0, sizeof(creds));

		rc = fsal_ceph_ll_setxattr(
			cmount, myself->i, export->sec_label_xattr,
			attrib_set->sec_label.slai_data.slai_data_val,
			attrib_set->sec_label.slai_data.slai_data_len, 0,
			&creds);
		if (rc < 0) {
			status = ceph2fsal_error(rc);
			goto out;
		}
	}

	/* Success */
	status = fsalstat(ERR_FSAL_NO_ERROR, 0);
out:

	if (need_share) {
		/* Release the temporary share. */
		update_share_counters_locked(obj_hdl, &myself->share,
					     FSAL_O_RDWR, FSAL_O_CLOSED);
	}

	return status;
}

/**
 * @brief Manage closing a file when a state is no longer needed.
 *
 * When the upper layers are ready to dispense with a state, this method is
 * called to allow the FSAL to close any file descriptors or release any other
 * resources associated with the state. A call to free_state should be assumed
 * to follow soon.
 *
 * @param[in] obj_hdl    File on which to operate
 * @param[in] state      state_t to use for this operation
 *
 * @return FSAL status.
 */

static fsal_status_t ceph_fsal_close2(struct fsal_obj_handle *obj_hdl,
				      struct state_t *state)
{
	struct ceph_handle *myself =
		container_of(obj_hdl, struct ceph_handle, handle);
	struct ceph_fd *my_fd =
		&container_of(state, struct ceph_state_fd, state)->ceph_fd;

	if (state->state_type == STATE_TYPE_SHARE ||
	    state->state_type == STATE_TYPE_NLM_SHARE) {
		/* This is a share state, we must update the share counters */
		update_share_counters_locked(obj_hdl, &myself->share,
					     my_fd->fsal_fd.openflags,
					     FSAL_O_CLOSED);
	}

	return close_fsal_fd(obj_hdl, &my_fd->fsal_fd, false);
}

/**
 * @brief Write wire handle
 *
 * This function writes a 'wire' handle to be sent to clients and
 * received from the.
 *
 * @param[in]     handle_pub  Handle to digest
 * @param[in]     output_type Type of digest requested
 * @param[in,out] fh_desc     Location/size of buffer for
 *                            digest/Length modified to digest length
 *
 * @return FSAL status.
 */

static fsal_status_t
ceph_fsal_handle_to_wire(const struct fsal_obj_handle *handle_pub,
			 uint32_t output_type, struct gsh_buffdesc *fh_desc)
{
	/* The private 'full' object handle */
	const struct ceph_handle *handle =
		container_of(handle_pub, const struct ceph_handle, handle);

	switch (output_type) {
		/* Digested Handles */
	case FSAL_DIGEST_NFSV3:
	case FSAL_DIGEST_NFSV4:
		if (fh_desc->len < sizeof(handle->key.hhdl)) {
			LogMajor(
				COMPONENT_FSAL,
				"digest_handle: space too small for handle.  Need %zu, have %zu",
				sizeof(handle->key.hhdl), fh_desc->len);
			return fsalstat(ERR_FSAL_TOOSMALL, 0);
		} else {
			struct ceph_host_handle *hhdl = fh_desc->addr;

			/* See comments in wire_to_host */
			hhdl->chk_ino = htole64(handle->key.hhdl.chk_ino);
			hhdl->chk_snap = htole64(handle->key.hhdl.chk_snap);
			hhdl->chk_fscid = htole64(handle->key.hhdl.chk_fscid);
			fh_desc->len = sizeof(*hhdl);
		}
		break;

	default:
		return fsalstat(ERR_FSAL_SERVERFAULT, 0);
	}

	return fsalstat(ERR_FSAL_NO_ERROR, 0);
}

/**
 * @brief Give a hash key for file handle
 *
 * This function locates a unique hash key for a given file.
 *
 * @param[in]  handle_pub The file whose key is to be found
 * @param[out] fh_desc    Address and length of key
 */

static void ceph_fsal_handle_to_key(struct fsal_obj_handle *handle_pub,
				    struct gsh_buffdesc *fh_desc)
{
	/* The private 'full' object handle */
	struct ceph_handle *handle =
		container_of(handle_pub, struct ceph_handle, handle);

	fh_desc->addr = &handle->key;
	fh_desc->len = sizeof(handle->key);
}

#ifdef USE_FSAL_CEPH_FSCRYPT
static void init_policy(char *kid, struct fscrypt_policy_v2 *policy)
{
	memset(policy, 0, safe_sizeof(*policy));
	policy->version = FSCRYPT_POLICY_V2;
	policy->contents_encryption_mode = FSCRYPT_MODE_AES_256_XTS;
	policy->filenames_encryption_mode = FSCRYPT_MODE_AES_256_CTS;
	policy->flags = FSCRYPT_POLICY_FLAGS_PAD_32;
	memcpy(policy->master_key_identifier, kid, FSCRYPT_KEY_IDENTIFIER_SIZE);
}
#endif

static fsal_status_t ceph_fsal_control(struct fsal_obj_handle *obj_hdl,
				       int operation, void *data)
{
	fsal_status_t status;

	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	struct ceph_handle *myself =
		container_of(obj_hdl, struct ceph_handle, handle);
#ifdef USE_FSAL_CEPH_FSCRYPT
	struct fscrypt_policy_v2 policy[1];
	char kid[FSCRYPT_KEY_IDENTIFIER_SIZE];
#endif

	switch (operation) {
#ifdef USE_FSAL_CEPH_FSCRYPT
	case FSCRYPT_SETKEY: {
		struct io_fscrypt_setkey *key = data;
		int retval = 0;

		status = fsalstat(ERR_FSAL_NO_ERROR, 0);
		retval = ceph_add_fscrypt_key(export->cmount, key->data,
					      key->keylen, kid, 0);
		if (retval < 0) {
			status = ceph2fsal_error(retval);
			break;
		}
		init_policy(kid, policy);
		retval = ceph_ll_set_fscrypt_policy_v2(export->cmount,
						       myself->i, policy);
		if (retval < 0) {
			status = ceph2fsal_error(retval);
			break;
		}
		myself->is_encrypted = 1;
	} break;
	case FSCRYPT_VERIFY_NOT_ENCRYPTED: {
		status = fsalstat(ERR_FSAL_NO_ERROR, 0);
		if (myself->is_encrypted) {
			status = fsalstat(ERR_FSAL_NOTSUPP, ENODATA);
		}
	} break;
#endif
	default:
		LogDebug(
			COMPONENT_FSAL,
			"CONTROL unsupported op=%d; hdl=%p export=%p myself=%p data=%p",
			operation, obj_hdl, export, myself, data);
		status = fsalstat(ERR_FSAL_NOTSUPP, ENOTSUP);
	}
	return status;
}

#ifdef USE_CEPH_LL_FALLOCATE
static fsal_status_t ceph_fsal_fallocate(struct fsal_obj_handle *obj_hdl,
					 state_t *state, uint64_t offset,
					 uint64_t length, bool allocate)
{
	fsal_status_t status = { 0, 0 }, status2;
	int retval = 0;
	struct ceph_fd *my_fd;
	struct ceph_fd temp_fd = { FSAL_FD_INIT, NULL };
	struct fsal_fd *out_fd;
	struct ceph_handle *myself =
		container_of(obj_hdl, struct ceph_handle, handle);
	int mode;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);

	/* Indicate a desire to start io and get a usable file descritor */
	status = fsal_start_io(&out_fd, obj_hdl, &myself->fd.fsal_fd,
			       &temp_fd.fsal_fd, state, FSAL_O_WRITE, false,
			       NULL, false, &myself->share);

	if (FSAL_IS_ERROR(status)) {
		LogFullDebug(COMPONENT_FSAL,
			     "fsal_start_io failed returning %s",
			     fsal_err_txt(status));
		goto exit;
	}

	my_fd = container_of(out_fd, struct ceph_fd, fsal_fd);

	mode = allocate ? 0 : FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE;
	CEPH_FSAL_TIME_CALL(CEPH_STAT_FALLOCATE,
			    retval = ceph_ll_fallocate(export->cmount,
						       my_fd->fd, mode, offset,
						       length));

	if (retval < 0) {
		status = ceph2fsal_error(retval);
		goto out;
	}

	CEPH_FSAL_TIME_CALL(CEPH_STAT_FSYNC,
			    retval = ceph_ll_fsync(export->cmount, my_fd->fd,
						   false));
	if (retval < 0)
		status = ceph2fsal_error(retval);

	GSH_AUTO_TRACEPOINT(
		fsal_ceph, ceph_falloc, TRACE_DEBUG,
		"Falloc. fileid: {}, mode: {}, offset: {}, length: {}",
		obj_hdl->fileid, mode, offset, length);

out:

	status2 = fsal_complete_io(obj_hdl, out_fd);

	LogFullDebug(COMPONENT_FSAL, "fsal_complete_io returned %s",
		     fsal_err_txt(status2));

	if (state == NULL) {
		/* We did I/O without a state so we need to release the temp
		 * share reservation acquired.
		 */

		/* Release the share reservation now by updating the counters.
		 */
		update_share_counters_locked(obj_hdl, &myself->share,
					     FSAL_O_WRITE, FSAL_O_CLOSED);
	}

exit:

	return status;
}
#endif

static fsal_status_t ceph_fsal_getxattrs(struct fsal_obj_handle *handle_pub,
					 xattrkey4 *xa_name,
					 xattrvalue4 *xa_value)
{
	int rc = 0;
	fsal_status_t status;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	const struct ceph_handle *handle =
		container_of(handle_pub, const struct ceph_handle, handle);
	char name[sizeof("user.") + NAME_MAX];

	/*
	 * The nfs client only deals with user.* xattrs, but doesn't send
	 * the namespace on the wire. We have to add it in here.
	 */
	rc = snprintf(name, sizeof(name), "user.%.*s", xa_name->utf8string_len,
		      xa_name->utf8string_val);
	if (rc >= sizeof(name))
		return ceph2fsal_error(-ENAMETOOLONG);

	rc = fsal_ceph_ll_getxattr(export->cmount, handle->i, name,
				   xa_value->utf8string_val,
				   xa_value->utf8string_len, &op_ctx->creds);

	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "GETXATTRS returned rc %d", rc);

		if (rc == -ERANGE) {
			status = fsalstat(ERR_FSAL_XATTR2BIG, 0);
			goto out;
		}
		if (rc == -ENODATA) {
			status = fsalstat(ERR_FSAL_NOXATTR, 0);
			goto out;
		}
		status = ceph2fsal_error(rc);
		goto out;
	}
	xa_value->utf8string_len = rc;

	LogDebug(COMPONENT_FSAL, "GETXATTRS %s is '%.*s'", name,
		 xa_value->utf8string_len, xa_value->utf8string_val);

	status = fsalstat(ERR_FSAL_NO_ERROR, 0);
out:
	return status;
}

static fsal_status_t ceph_fsal_setxattrs(struct fsal_obj_handle *handle_pub,
					 setxattr_option4 option,
					 xattrkey4 *xa_name,
					 xattrvalue4 *xa_value)
{
	int rc = 0;
	int flags;
	fsal_status_t status = { 0, 0 };
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	const struct ceph_handle *handle =
		container_of(handle_pub, const struct ceph_handle, handle);
	char name[sizeof("user.") + NAME_MAX];

	/*
	 * The nfs client only deals with user.* xattrs, but doesn't send
	 * the namespace on the wire. We have to add it in here.
	 */
	rc = snprintf(name, sizeof(name), "user.%.*s", xa_name->utf8string_len,
		      xa_name->utf8string_val);
	if (rc >= sizeof(name))
		return ceph2fsal_error(-ENAMETOOLONG);

	switch (option) {
	case SETXATTR4_EITHER:
		flags = 0;
		break;
	case SETXATTR4_CREATE:
		flags = XATTR_CREATE;
		break;
	case SETXATTR4_REPLACE:
		flags = XATTR_REPLACE;
		break;
	default:
		return ceph2fsal_error(-EINVAL);
	}

	LogDebug(COMPONENT_FSAL, "SETXATTR of %s to %*.s", name,
		 xa_value->utf8string_len, xa_value->utf8string_val);
	rc = fsal_ceph_ll_setxattr(export->cmount, handle->i, name,
				   xa_value->utf8string_val,
				   xa_value->utf8string_len, flags,
				   &op_ctx->creds);
	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "SETXATTRS returned rc %d", rc);
		if (rc == -ERANGE) {
			status = fsalstat(ERR_FSAL_XATTR2BIG, 0);
			goto out;
		}
		if (rc == -ENODATA) {
			status = fsalstat(ERR_FSAL_NOXATTR, 0);
			goto out;
		}
		status = ceph2fsal_error(rc);
		goto out;
	}
	status = fsalstat(ERR_FSAL_NO_ERROR, 0);
out:
	return status;
}

static fsal_status_t ceph_fsal_removexattrs(struct fsal_obj_handle *handle_pub,
					    xattrkey4 *xa_name)
{
	int rc = 0;
	fsal_status_t status = { 0, 0 };
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	const struct ceph_handle *handle =
		container_of(handle_pub, const struct ceph_handle, handle);
	char name[sizeof("user.") + NAME_MAX];

	/*
	 * The nfs client only deals with user.* xattrs, but doesn't send
	 * the namespace on the wire. We have to add it in here.
	 */
	rc = snprintf(name, sizeof(name), "user.%.*s", xa_name->utf8string_len,
		      xa_name->utf8string_val);
	if (rc >= sizeof(name))
		return ceph2fsal_error(-ENAMETOOLONG);

	rc = fsal_ceph_ll_removexattr(export->cmount, handle->i, name,
				      &op_ctx->creds);
	if (rc < 0) {
		if (rc == -ERANGE) {
			status = fsalstat(ERR_FSAL_XATTR2BIG, 0);
			goto out;
		}
		if (rc == -ENODATA) {
			status = fsalstat(ERR_FSAL_NOXATTR, 0);
			goto out;
		}
		LogDebug(COMPONENT_FSAL, "REMOVEXATTR returned rc %d", rc);
		status = ceph2fsal_error(rc);
		goto out;
	}
	status = fsalstat(ERR_FSAL_NO_ERROR, 0);
out:
	return status;
}

static fsal_status_t ceph_fsal_listxattrs(struct fsal_obj_handle *handle_pub,
					  uint32_t maxbytes,
					  nfs_cookie4 *lxa_cookie,
					  bool_t *lxr_eof,
					  xattrlist4 *lxr_names)
{
	char *buf = NULL;
	int rc, loop;
	size_t listlen = 0;
	struct ceph_export *export =
		container_of(op_ctx->fsal_export, struct ceph_export, export);
	const struct ceph_handle *handle =
		container_of(handle_pub, const struct ceph_handle, handle);
	UserPerm *perms = user_cred2ceph(&op_ctx->creds);
	fsal_status_t status;

	if (!perms)
		return fsalstat(ERR_FSAL_NOMEM, ENOMEM);

	/* Log Message */
	LogFullDebug(COMPONENT_FSAL, "in cookie %llu length %d",
		     (unsigned long long)lxa_cookie, maxbytes);

	/* Get a listing, but give up if we keep getting ERANGE back. */
	loop = 0;
	do {
		rc = ceph_ll_listxattr(export->cmount, handle->i, NULL, 0,
				       &listlen, perms);
		if (rc < 0) {
			status = ceph2fsal_error(rc);
			goto out;
		}

		gsh_free(buf, MEM_COMP_FSAL);
		buf = gsh_malloc(listlen, MEM_COMP_FSAL);
		rc = ceph_ll_listxattr(export->cmount, handle->i, buf, listlen,
				       &listlen, perms);
	} while (rc == -ERANGE && loop++ < 5);

	if (rc < 0) {
		LogDebug(COMPONENT_FSAL, "ceph_ll_listxattr returned rc %d",
			 rc);
		if (rc == -ERANGE) {
			status = fsalstat(ERR_FSAL_SERVERFAULT, 0);
			goto out;
		}
		status = ceph2fsal_error(rc);
		goto out;
	}

	status = fsal_listxattr_helper(buf, listlen, maxbytes, lxa_cookie,
				       lxr_eof, lxr_names);
out:
	gsh_free(buf, MEM_COMP_FSAL);
	ceph_userperm_destroy(perms);
	return status;
}

/**
 * @brief Override functions in ops vector
 *
 * This function overrides implemented functions in the ops vector
 * with versions for this FSAL.
 *
 * @param[in] ops Handle operations vector
 */

void handle_ops_init(struct fsal_obj_ops *ops)
{
	fsal_default_obj_ops_init(ops);

	ops->release = ceph_fsal_release;
	ops->merge = ceph_fsal_merge;
	ops->lookup = ceph_fsal_lookup;
	ops->mkdir = ceph_fsal_mkdir;
	ops->mknode = ceph_fsal_mknode;
	ops->readdir = ceph_fsal_readdir;
	ops->symlink = ceph_fsal_symlink;
	ops->readlink = ceph_fsal_readlink;
	ops->getattrs = ceph_fsal_getattrs;
	ops->link = ceph_fsal_link;
	ops->rename = ceph_fsal_rename;
	ops->unlink = ceph_fsal_unlink;
	ops->close = ceph_fsal_close;
	ops->handle_to_wire = ceph_fsal_handle_to_wire;
	ops->handle_to_key = ceph_fsal_handle_to_key;
	ops->open2 = ceph_fsal_open2;
	ops->status2 = ceph_fsal_status2;
	ops->reopen2 = ceph_fsal_reopen2;
	ops->read2 = ceph_fsal_read2;
	ops->write2 = ceph_fsal_write2;
	ops->commit2 = ceph_fsal_commit2;
#ifdef USE_FSAL_CEPH_SETLK
	ops->lock_op2 = ceph_fsal_lock_op2;
#endif
#ifdef USE_FSAL_CEPH_LL_DELEGATION
	ops->lease_op2 = ceph_fsal_lease_op2;
#endif
	ops->setattr2 = ceph_fsal_setattr2;
	ops->close2 = ceph_fsal_close2;
	ops->close_func = ceph_close_func;
	ops->reopen_func = ceph_reopen_func;
#ifdef CEPH_PNFS
	handle_ops_pnfs(ops);
#endif /* CEPH_PNFS */
	ops->control = ceph_fsal_control;
#ifdef USE_CEPH_LL_FALLOCATE
	ops->fallocate = ceph_fsal_fallocate;
#endif
	ops->getxattrs = ceph_fsal_getxattrs;
	ops->setxattrs = ceph_fsal_setxattrs;
	ops->listxattrs = ceph_fsal_listxattrs;
	ops->removexattrs = ceph_fsal_removexattrs;
}
