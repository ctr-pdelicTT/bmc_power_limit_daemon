Galaxy power daemon v3
======================
Preserves v2b I2C protocol and 100ms cycle. Commands accepted only at cycle boundaries.

Build on Ubuntu x86_64:
  arm-linux-gnueabihf-gcc -O2 -Wall -Wextra -static -o galaxy-power-daemon-3 galaxy-power-daemon-3.c
  arm-linux-gnueabihf-gcc -O2 -Wall -Wextra -static -o galaxy-powerctl galaxy-powerctl.c

Copy binaries to BMC /tmp for initial test; do not start another power daemon simultaneously.
  /tmp/galaxy-power-daemon-3 6750
  /tmp/galaxy-powerctl get
  /tmp/galaxy-powerctl set 7000

For persistence, copy both to /usr/local/bin, seed saved limit by running once with argument,
then install galaxy-power-pi.service in /etc/systemd/system and enable only after manual validation.
The old galaxy-power.service is intentionally not modified.

Security: socket and state files are root-only. Commands require root.
