// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * Configure-time probe: ZeroCopyClient may dirty ObjectCacher only when
 * ceph_bufferlist_zerocopy_supports_oc() is non-zero. Symbol presence alone
 * is insufficient — refuse builds export the probe and return 0.
 */
#include <cephfs/ceph_buffer.h>

int main(void)
{
	return ceph_bufferlist_zerocopy_supports_oc() ? 0 : 1;
}
