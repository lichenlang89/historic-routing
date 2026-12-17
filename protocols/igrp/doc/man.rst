.. SPDX-License-Identifier: GPL-2.0-or-later

IGRPD
=====

.. include:: defines.rst
.. |DAEMON| replace:: igrpd

SYNOPSIS
--------

|DAEMON| |synopsis-options-hv|

|DAEMON| |synopsis-options|

DESCRIPTION
-----------

``igrpd`` is the experimental historic-routing IGRP daemon, implementing
the classful distance-vector protocol described by Hedrick (1991) over
raw IPv4 protocol 9. It sends learned routes to a matching Zebra over
ZAPI with administrative distance 141 and display code ``J`` (Cisco's
original ``I`` is taken by IS-IS in FRR). Zebra, libfrr and vtysh must
come from the same build.

Configure ``igrp local-as``, ``igrp timers``, ``igrp metric weights``,
``igrp network`` and ``igrp interface`` at the top configuration level.
Defaults are AS 0 (disabled), timers 90/270/280/630 seconds, weights
1 0 1 0 0, and interface bandwidth 100000 kbps with delay 10
(100 microseconds). Configuration changes take effect immediately.

OPTIONS
-------

.. include:: common-options.rst

LIMITATIONS
-----------

Default VRF, classful IPv4, variance fixed at 1, no authentication, no
candidate-default selection and no redistribution into IGRP. Exterior
routes are installed as ordinary routes. This is an experimental
recreation of a historic protocol; use isolated networks.

FILES
-----

|INSTALL_PREFIX_SBIN|/igrpd
   Daemon binary.

|INSTALL_PREFIX_ETC|/igrpd.conf
   Independent daemon configuration, used by the package service.

.. include:: epilogue.rst
