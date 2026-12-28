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

# Kiểm thử parser HTTP và các trường hợp đầu vào lỗi
make -C src test-http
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


## Các điểm đã chỉnh sửa theo vòng đánh giá P1

1. Kernel button driver debounce cạnh GPIO và dùng `delayed_work` để xác nhận
   giữ nút đủ 5 giây; phát `GW_BTN_EVENT_LONG_PRESS` đúng một lần. Userspace
   không tự tính delta PRESS/RELEASE nữa.
2. Lưu cấu hình Wi-Fi dùng `lstat()` để xác nhận `/etc/devlinux` là thư mục,
   ghi đủ dữ liệu, kiểm tra `fchmod()`, `fsync()` và `rename()`, sau đó đồng bộ
   thư mục cha.
3. Chuyển chế độ Wi-Fi kiểm tra kết quả dừng dịch vụ cũ. Soft AP chỉ được công
   bố sẵn sàng khi cả `hostapd` và `dnsmasq` hoạt động; nếu lỗi sẽ dừng các dịch
   vụ đã khởi chạy và thu hồi địa chỉ IP.
4. Station chờ `wpa_state=COMPLETED` trước khi chạy DHCP; sau đó tiếp tục xác
   nhận IPv4. Nếu thất bại, dừng `wpa_supplicant` và xóa địa chỉ cũ trước khi
   thử quay lại Soft AP.
5. Gửi HTTP kiểm tra kết quả gửi phần đầu và phần nội dung; lỗi gửi được ghi
   nhật ký và kết nối sẽ được đóng ở luồng gọi.
6. Gửi dữ liệu SPI hỗ trợ ghi từng phần và thử lại khi bị ngắt bởi tín hiệu.
   Nếu một phần của khung hình không gửi được, khung hình bị hủy, luồng màn
   hình đánh dấu lỗi và ngừng vẽ để tránh coi khung hình dở dang là hoàn chỉnh.
7. Luồng LED kiểm tra số byte ghi thực tế; luồng chính kiểm tra kết quả tạo
   từng luồng và chỉ chờ các luồng đã tạo thành công.
8. Driver relay đọc lại mức logic sau lệnh đặt GPIO để phát hiện lỗi hoặc sai
   lệch. API `gpiod_set_value_cansleep()` của nhân Linux trả về `void`, vì vậy
   không thể kiểm tra mã trả về trực tiếp từ hàm này; bước đọc lại là kiểm tra
   khả thi ở tầng driver.

## Kiểm tra sau khi chép mã

```sh
make -C src clean all
make -C /lib/modules/$(uname -r)/build M=$PWD/src/driver clean
make -C /lib/modules/$(uname -r)/build M=$PWD/src/driver modules
```

Các lệnh trên chỉ xác nhận biên dịch. Cần nạp driver và chạy thử trên đúng
Raspberry Pi, đúng nhân Linux, đúng phiên bản libgpiod và phần cứng thực tế.
Không đánh dấu các ca kiểm thử là đạt nếu chưa có nhật ký thực thi.

Xem nhật ký dịch vụ:

```sh
sudo journalctl -u devlinux-gateway.service -b
sudo journalctl -u devlinux-gateway.service -f
```

## Đối chiếu vòng review mới nhất

Xem `DESIGN-final-82.md` (đã đồng bộ cơ chế P1-M1), `docs/review_response.md`
và `docs/test_report.md`. Các ca kiểm thử phần cứng vẫn để NOT RUN cho tới khi
được chạy trên Raspberry Pi thực tế; không dùng kết quả kiểm tra cú pháp thay
cho xác nhận hoạt động phần cứng.
