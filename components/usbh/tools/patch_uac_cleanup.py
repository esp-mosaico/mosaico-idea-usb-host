#!/usr/bin/env python3
"""Generate the project-local UAC 1.5.0 error cleanup fix, without editing the dependency."""
import argparse
import pathlib

OLD = '''fail:
    if (uac_iface) {
        uac_host_interface_delete(uac_iface);
    }
    if (new_device) {
        _uac_host_device_delete(uac_device);
    }
    if (dev_hdl) {
        usb_host_device_close(s_uac_driver->client_handle, dev_hdl);
    }
    if (uac_iface->ringbuf) {
        vRingbufferDelete(uac_iface->ringbuf);
    }
    return ret;
}'''

NEW = '''fail:
    /* Descriptor rejection can leave no interface. Release its ring buffer
     * before deleting the interface, which frees the owning structure. */
    if (uac_iface) {
        if (uac_iface->ringbuf) {
            vRingbufferDelete(uac_iface->ringbuf);
            uac_iface->ringbuf = NULL;
        }
        uac_host_interface_delete(uac_iface);
    }
    if (new_device) {
        _uac_host_device_delete(uac_device);
    }
    if (dev_hdl) {
        usb_host_device_close(s_uac_driver->client_handle, dev_hdl);
    }
    return ret;
}'''

def patch(source):
    if source.count(OLD) != 1:
        raise ValueError('Pinned UAC device-open cleanup changed; review the project patch')
    return source.replace(OLD, NEW, 1)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=pathlib.Path)
    parser.add_argument('output', type=pathlib.Path)
    args = parser.parse_args()
    result = patch(args.source.read_text())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if not args.output.exists() or args.output.read_text() != result:
        args.output.write_text(result)

if __name__ == '__main__':
    main()
