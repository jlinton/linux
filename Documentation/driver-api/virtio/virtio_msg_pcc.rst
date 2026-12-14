.. SPDX-License-Identifier: GPL-2.0-only

Virtio-msg over ACPI PCC
========================

This experimental driver uses virtio-msg AMP queues for messages and
extended PCC for doorbells. The peer must initialize the layout defined
in include/uapi/linux/virtio_msg_amp_shmem.h and have DMA access to the
virtqueues.

ACPI binding
------------

Set the platform device's ``_HID`` to ``LNRO0006``. Supply the following
``_DSD`` properties under the Device Properties UUID
(``daffd814-6eba-4d8c-8a91-bc9bbf4aa301``).

* Set "tx-subspace-id" to the zero-based index of a dedicated type 3
  PCCT subspace with interrupt completion and no access rate limit.
* Optionally set "rx-subspace-id" to the index of a dedicated type 4
  subspace for peer notifications. Otherwise the driver polls the receive
  queue every 5 ms after the first outgoing message.

The first memory resource in _CRS must cover reserved shared RAM starting
at the AMP layout header. Keep it separate from PCC header regions. Set
_CCA to Zero for a noncoherent peer. The driver maps noncoherent AMP RAM
write-combining and coherent AMP RAM write-back.

For a display that replaces the boot framebuffer, set "boot-framebuffer-shared"
to One and supply the reserved display aperture as the second memory resource
in _CRS. The aperture must contain the boot framebuffer. The transport exposes
it to virtio-gpu as its host-visible shared memory region. Linux detaches the
firmware framebuffer driver before claiming the aperture.

Command zero signals that the receiver should drain its queue. Kicks may
coalesce. The command has no payload and the peer must signal completion
within one second. A failed transmit stops further doorbells until reprobe.

Build
-----

With ACPI and PCC enabled, select CONFIG_VIRTIO_MSG_PCC as a module.
This also selects the AMP and virtio-msg core. In a configured tree with
a matching Module.symvers, build all three together::

  make drivers/virtio/virtio_msg_transport.ko \
       drivers/virtio/virtio_msg_amp.ko \
       drivers/virtio/virtio_msg_pcc.ko
