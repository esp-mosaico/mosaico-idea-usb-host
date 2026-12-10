// SPDX-License-Identifier: Apache-2.0
// Compile the complete owned wrapper against a recording-only HAL.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr,"FAIL line%d: %s\n",__LINE__,#x); exit(2); } } while (0)
#include "ctd_actual.c"

static struct { usb_dwc_hal_chan_t *channel; void *list; int length, start; unsigned calls; } called;

void __real_usb_dwc_hal_chan_activate(usb_dwc_hal_chan_t *channel, void *list, int length, int start)
{
    called.channel = channel;
    called.list = list;
    called.length = length;
    called.start = start;
    called.calls++;
}

int main(void)
{
    usb_dwc_hal_chan_t channel = {0};
    int list[128] = {0};
    const int starts[] = {0, 1, 37, 63};
    const int lengths[] = {1, 64};
    /* Check every transfer type, active flag and software-ring boundary. The
     * wrapper must forward the same pointers and leave channel/list state alone. */
    for (unsigned type = 0; type < 4; type++) {
        for (unsigned active = 0; active < 2; active++) {
            channel.type = type;
            channel.flags.active = active;
            usb_dwc_hal_chan_t before = channel;
            for (unsigned i = 0; i < sizeof(starts) / sizeof(starts[0]); i++) {
                for (unsigned j = 0; j < sizeof(lengths) / sizeof(lengths[0]); j++) {
                    unsigned calls = called.calls;
                    __wrap_usb_dwc_hal_chan_activate(&channel, list, lengths[j], starts[i]);
                    CHECK(called.calls == calls + 1);
                    CHECK(called.channel == &channel && called.list == list && called.length == lengths[j]);
                    CHECK(called.start == ((CTD_S31 && type == USB_DWC_XFER_TYPE_ISOCHRONOUS) ? 0 : starts[i]));
                    CHECK(memcmp(&channel, &before, sizeof(channel)) == 0);
                }
            }
        }
    }
    __wrap_usb_dwc_hal_chan_activate(NULL, NULL, 3, 2);
    CHECK(called.calls == 65);
    CHECK(called.channel == NULL && called.list == NULL && called.start == 2 && called.length == 3);
    for (unsigned i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
        CHECK(list[i] == 0);
    }
    printf("PASS actual CTD wrapper/ABI forwarding: %u assertions target=%d\n", checks, CTD_S31);
    return 0;
}
