# kernel/net/net.mk - network options for `make run`, `run-headless`, `run-term`, `debug`
# (included by the top-level Makefile). Owned by networking; see docs/network.md.
#
#   NET=1            attach a network card (default); NET=0: none (the old "-net none")
#   NIC=e1000        QEMU device model: e1000 (Intel 82540EM, as UTM), e1000e (82574L, MSI),
#                    e1000-82545em, or any other QEMU NIC (kern36 then reports "no driver")
#   NET_FWD=...      host port forwards for user-mode networking, comma separated, e.g.
#                    NET_FWD=tcp::8080-:80,tcp::2323-:23  (off by default: two QEMUs with the
#                    same forward cannot both start)
#   NETDEV=...       replace the whole -netdev backend (default: user-mode networking, the
#                    guest gets 10.0.2.15 by DHCP, gateway 10.0.2.2, DNS 10.0.2.3)
# The kernel command line option net=poll|intx|msi|off chooses the interrupt mode
# (e.g. make run CMDLINE="net=poll").
NET ?= 1
NIC ?= e1000
NET_FWD ?=
net_comma := ,
NETDEV ?= user,id=n0$(if $(NET_FWD),$(net_comma)$(subst $(net_comma),$(net_comma)hostfwd=,hostfwd=$(NET_FWD)))
ifeq ($(NET),1)
QEMU_FLAGS := $(subst -net none,-netdev $(NETDEV) -device $(NIC)$(net_comma)netdev=n0,$(QEMU_FLAGS))
endif
