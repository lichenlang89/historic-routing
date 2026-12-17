.. SPDX-License-Identifier: GPL-2.0-or-later

.. _igrp:

Experimental IGRP
=================

``igrpd`` implements the historic Cisco Interior Gateway Routing Protocol
as described by Charles L. Hedrick, "An Introduction to IGRP" (1991),
over raw IPv4 protocol 9. Build it with ``--enable-igrpd`` and use zebra,
vtysh and libfrr from the same build. Zebra owns the RIB and kernel
routes. IGRP routes use type ``igrp``, administrative distance 141 and
display code ``J``; Cisco's original ``I`` is already taken by IS-IS in
FRR, so this implementation uses the unoccupied ``J``.

IGRP is a classful distance-vector protocol. Updates are broadcast on
enabled interfaces and carry interior (subnets of the interface's major
network), system (other major networks in the AS) and exterior routes.
Routes crossing a major-network boundary are automatically summarized
to the classful major network. The composite metric is
``[K1*BW + K2*BW/(256-load) + K3*delay] * [K5/(reliability+K4)]`` where
BW is ``10^7 / minimum bandwidth in kbps`` and delay is the path delay
in tens of microseconds; with the default weights K1=K3=1 and
K2=K4=K5=0 the metric is simply BW + delay. Split horizon with poisoned
reverse, triggered updates and invalid/holddown/flush aging are
implemented; variance is fixed at 1, so only the best path is installed.

Configuration
-------------

Commands are at the top configuration level::

   igrp local-as 100
   igrp timers 90 270 280 630
   igrp metric weights 1 0 1 0 0
   igrp network 10.0.0.0
   igrp network 172.16.0.0
   igrp interface eth0 bandwidth 100000 delay 10

``igrp local-as (1-65535)`` sets the local AS; neighbors must use the
same AS. ``no igrp local-as [AS]`` resets it to zero and disables all
interfaces. Changing the AS takes effect immediately and clears learned
routes.

``igrp timers UPDATE INVALID HOLDDOWN FLUSH`` sets the timers in
seconds, each 1-65535; the defaults are 90/270/280/630 (update
broadcasts are jittered by up to 15%). ``no igrp timers`` restores the
defaults. A path not refreshed within the invalid time is withdrawn and
its destination enters holddown; after the flush time the destination
record is removed.

``igrp metric weights K1 K2 K3 K4 K5`` sets the composite-metric
weights, each 0-255; ``no igrp metric weights`` restores ``1 0 1 0 0``.
All routers in the AS should use the same weights.

``[no] igrp network A.B.C.D`` enables IGRP on interfaces that have an
address in the given classful major network (the address must be the
major network itself, with no host bits). Removing a network statement
disables the affected interfaces immediately and poisons the routes
that were advertised through them.

``igrp interface WORD [bandwidth KBPS] [delay UNITS]`` overrides the
metric parameters of an interface: bandwidth in kbps (1-10000000) and
delay in tens of microseconds (1-16777215). The defaults are
100000 kbps and delay 10 (100 microseconds). ``no igrp interface WORD``
removes the override; the ``bandwidth`` and ``delay`` forms reset one
parameter. Changes take effect immediately.

Observability
-------------

Use ``show ip igrp neighbors [detail] [json]`` for neighbors heard from
recently (IGRP has no explicit adjacency; a neighbor is a source of
recent updates), ``show ip igrp routes [json]`` for connected and
learned routes with metric, next hop and holddown state, and
``show ip route igrp`` for the zebra RIB view. ``clear ip igrp routes``
drops learned routes and solicits fresh updates with a request.

Protocol scope
--------------

The implementation supports the default VRF, class A/B/C IPv4 networks,
up to 64 interfaces, 1024 destinations and 8 candidate paths per
destination, and at most 104 entries per update packet (larger tables
are sent as several updates). Interior routes are installed with the
receiving interface's subnet mask, as in the original classful design.
Exterior routes are carried and installed as ordinary routes; candidate
default selection, multiple types of service, authentication, route
maps and redistribution into IGRP are not implemented. Reliability and
load of local interfaces are fixed at 255 and 1 rather than measured,
and the advertised MTU is capped at 1500. During holddown, new
information with a worse metric than the previous best is rejected,
while a refresh from the same neighbor or information no worse than the
previous best is accepted; this is a simplification of Hedrick's
stricter rule that no new path is accepted during holddown. Receive
processing, request replies and triggered updates are rate-limited per
interface, and malformed packets are dropped whole without changing
state. Use isolated experimental networks.

Validation
----------

The codec and route logic have a standalone unit test
(``protocols/igrp/tests/test_packet.c``) with a hand-built golden wire
sample covering interior, system and exterior entries, malformed-packet
rejection, metric computation, aging and rate limiting; it builds and
runs without FRR under AddressSanitizer and UndefinedBehaviorSanitizer.
The full daemon is validated by building it into FRR and running the
container lab under ``lab/igrp``. Interoperability with historical
Cisco implementations has not been tested.
