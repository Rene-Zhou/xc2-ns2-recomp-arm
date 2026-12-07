// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/kernel.h"
#include "nxrt/services.h"
namespace nxrt::services {
void ServiceEvent::signal() {
    st_->signaled = true;
    kernel::notify_waitable_changed();
}

}  // namespace nxrt::services
