// SPDX-License-Identifier: Apache-2.0
// S31 DescDMA ISO CTD is selected by the current frame, not by software.
#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"
#include "hal/usb_dwc_hal.h"

#if defined(CONFIG_IDF_TARGET_ESP32S31) && CONFIG_IDF_TARGET_ESP32S31
#define CTD_S31 1
#else
#define CTD_S31 0
#endif

_Static_assert(USB_DWC_XFER_TYPE_ISOCHRONOUS == 1, "Pinned HAL transfer type changed");
#if CTD_S31 && UINTPTR_MAX == UINT32_MAX
_Static_assert(sizeof(usb_dwc_hal_chan_t) == 20 && offsetof(usb_dwc_hal_chan_t, regs) == 4 &&
               offsetof(usb_dwc_hal_chan_t, type) == 12, "Pinned S31 HAL channel ABI changed");
#endif

void __real_usb_dwc_hal_chan_activate(usb_dwc_hal_chan_t *channel, void *list, int length, int start);

void __wrap_usb_dwc_hal_chan_activate(usb_dwc_hal_chan_t *channel, void *list, int length, int start)
{
    int effective = start;
#if CTD_S31
    if (channel && channel->type == USB_DWC_XFER_TYPE_ISOCHRONOUS) {
        effective = 0;
    }
#endif
    /* Preserve software ring indices: only the hardware CTD argument changes.
     * Real HAL keeps PING/NTD/CHENA ordering and its existing active assertion. */
    __real_usb_dwc_hal_chan_activate(channel, list, length, effective);
}
