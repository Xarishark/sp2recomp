// nn::friends / presence at the API level.
//
// The game's FriendPresenceMgr calls these from the enl task thread; the SDK implementations go through the
// friends:u service, which the port stubs, so the service object the SDK caches is null and Declare*OnlinePlaySession
// dereferences it.  The port is offline: every one of these is a successful no-op (the presence manager treats that as
// "presence not available" and moves on).
#include <nx/runtime.h>

namespace nx {

namespace {

void Ok(CPU& c) { c.x[0] = 0; }

}  // namespace

NX_HLE("_ZN2nn7friends10InitializeEv", Ok);
NX_HLE("_ZN2nn7friends12SetAllocatorEPFPvmEPFvS1_mE", Ok);
NX_HLE("_ZN2nn7friends12UserPresence10InitializeERKNS_7account3UidE", Ok);
NX_HLE("_ZN2nn7friends12UserPresence11SetAppValueEPKcS3_", Ok);
NX_HLE("_ZN2nn7friends12UserPresence6CommitEv", Ok);
NX_HLE("_ZN2nn7friends28DeclareOpenOnlinePlaySessionERKNS_7account3UidE", Ok);
NX_HLE("_ZN2nn7friends29DeclareCloseOnlinePlaySessionERKNS_7account3UidE", Ok);
NX_HLE("_ZN2nn7friends17NotificationQueue10InitializeERKNS_7account3UidE", Ok);
NX_HLE("_ZN2nn7friends17NotificationQueue8FinalizeEv", Ok);
NX_HLE("_ZN2nn7friends17NotificationQueue3PopEPNS0_16NotificationInfoE",
       [](CPU& c) { c.x[0] = 0x2EE202; });  // nn::Result: no notification queued

}  // namespace nx
