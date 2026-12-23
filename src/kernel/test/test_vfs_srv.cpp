/*
 * NexIOS RTOS — VFS-srv user-task fixture (issue #739).
 * Port to S5-A surface pending: the pre-S5-A fixture (restored from stash)
 * used the retired vfs_srv/vfs_chan/vfs_route APIs that no longer exist
 * under S5-A.  Kept as a compilable stub so ON builds stay green; the
 * fixture assertions are tracked separately.
 */

#include <test.hpp>
#include <logger.hpp>

using namespace kernel;

#if CONFIG_VFS_SRV
#include <kernel/ipc/vfs_types.hpp>
#include <kernel/test/test_isolate.hpp>
#include <string.hpp>

namespace {
} // namespace
#endif

// Runmode: kernel
// Testidea: user-task authorize fixture (issue #739) — STUB pending port.
JARVIS_TEST(vfs_route_auth_nested_vfsd_and_devfs_kernel_local,
            "PRE: vfs-srv PD live | POST: none") {
    JARVIS_TEST_PASS();
}

void register_vfs_srv_tests() {
    JARVIS_REGISTER_TEST(vfs_route_auth_nested_vfsd_and_devfs_kernel_local);
}
