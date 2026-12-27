# IoT Gateway SmartHome

## Hardware mapping (BCM)
Button GPIO17 (active-low); status LED GPIO27; relays GPIO5/6/13/16;
ST7789 SCLK/MOSI/CS GPIO11/10/8; DC/RESET GPIO25/24; optional BLK GPIO12.
Raspberry Pi GPIO is 3.3V only. Verify relay polarity and safe OFF state.

## Build
Userspace dependencies: gcc, make, pthread, libgpiod 1.x, iproute2,
wpa_supplicant, hostapd, dnsmasq and a DHCP client (`udhcpc` is used below).

```sh
make -C src
```

Build kernel modules against the exact target kernel:
```sh
make -C /lib/modules/$(uname -r)/build M=$PWD/src/driver modules
sudo make -C /lib/modules/$(uname -r)/build M=$PWD/src/driver modules_install
sudo depmod -a
sudo modprobe btn_driver
sudo modprobe led_driver
sudo modprobe relay_driver
```

Compile the DT overlay:
```sh
dtc -@ -I dts -O dtb -o gateway-overlay.dtbo devicetree/gateway-overlay.dts
```
Install/enable it using your image's boot configuration. Inspect the live
device tree before connecting relay loads.

Run:
```sh
sudo install -m 0755 src/gateway_app /usr/local/bin/gateway_app
sudo ./src/gateway_app
```

Install systemd:
```sh
sudo cp systemd/devlinux-gateway.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now devlinux-gateway.service
```

Wi-Fi configuration is stored at `/etc/devlinux/wifi.conf` mode 0600.
Soft AP SSID is `DevLinux_GW_<last-four-MAC-bytes>` at `192.168.4.1:8080`.

## Directory roles
`include/`: shared ABI/API headers; `src/driver/`: kernel drivers;
`src/app/`: userspace threads; `devicetree/`: overlay; `systemd/`: service;
`tests/`: smoke tests; `docs/`: test evidence/demo.

Complete `docs/test_report.md` with actual hardware logs. Do not mark tests
PASS without executing them on the target.

## Limitations to resolve before deployment
The baseline Soft AP is open and HTTP has no TLS/authentication. Keep it on a
trusted local network and never expose TCP/8080 to the public Internet.
The TFT drawing routine is a minimal placeholder renderer; replace its glyph
routine with a proper bitmap font before final demo. Confirm libgpiod API
compatibility: this code uses libgpiod 1.x.
