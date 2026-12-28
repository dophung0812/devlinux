# Báo cáo xử lý Gate Review P1

## Các nhận xét được xử lý

| Nhận xét | Thay đổi | Bằng chứng mã nguồn |
|---|---|---|
| P1-M1 FAIL | Chuyển phát hiện giữ >=5 giây vào kernel bằng `delayed_work`; thêm event `GW_BTN_EVENT_LONG_PRESS`; userspace chỉ gửi request Soft AP. | `src/driver/btn_driver.c`, `include/gw_btn.h`, `src/app/btn_thread.c` |
| LED resource management HIGH | `led_remove()` chặn writer mới, gọi `cancel_delayed_work_sync()` và chỉ đặt GPIO OFF sau khi work đã kết thúc. `kref` giữ cấu trúc thiết bị còn sống cho tới khi file descriptor cuối cùng đóng. | `src/driver/led_driver.c` |
| Relay error handling HIGH | Readback tối đa 3 lần, delay ngắn, trả errno/EIO và ghi relay ID, expected/actual vào kernel log. Userspace cũng ghi ID và lý do ioctl lỗi. `kref` giữ cấu trúc thiết bị an toàn với file descriptor còn mở. Kernel dùng `dev_err()` thay cho `syslog()` vì syslog là API userspace. | `src/driver/relay_driver.c`, `src/app/webserver.c` |
| Button thread safety MEDIUM | `spinlock_t state_lock` bảo vệ timestamp, mức GPIO, trạng thái nhấn, cờ long-press và remove; FIFO có lock riêng. `kref` bảo vệ vòng đời cấu trúc khi file descriptor còn mở sau remove. | `src/driver/btn_driver.c` |
| Wi-Fi popen/EINTR MEDIUM | Bỏ `popen/pclose`; thay bằng pipe + fork/exec + poll + waitpid, deadline, SIGTERM/SIGKILL và đóng pipe trong mọi nhánh. Lệnh hệ thống cũng có timeout. | `src/app/wifi_manager.c` |
| HTTP send handling MEDIUM | `send_all()` xử lý EINTR/EAGAIN, dừng ngay khi lỗi; `respond()` trả mã lỗi; caller đóng socket. Parser giới hạn header/body/thời gian, từ chối Content-Length trùng và Transfer-Encoding. | `src/app/webserver.c` |

## Các kiểm tra bổ sung

- Kiểm tra SSID, password, URL-encoding, relay ID và relay state trước khi dùng.
- Hỗ trợ mạng Wi-Fi mở, mật khẩu WPA dạng 8–63 ký tự và PSK 64 ký tự hex.
- Đọc file cấu hình có kiểm tra regular file, kích thước chính xác, `O_NOFOLLOW`, CRC và null terminator.
- Các lần ghi socket, pipe, file và SPI xử lý ghi thiếu/EINTR ở các hàm tương ứng.
- Không ghi mật khẩu Wi-Fi vào log hoặc phản hồi HTTP.

## Kết quả tự kiểm tra trong môi trường hiện tại

- `gcc -Wall -Wextra -Werror -O2 -I../include -pthread -fsyntax-only` cho các
  tệp userspace không phụ thuộc trực tiếp `gpiod.h`: PASS.
- `tests/test_webserver_parser.c`: PASS cho POST hợp lệ, URL escape sai,
  Content-Length trùng, body vượt giới hạn, Transfer-Encoding không hỗ trợ,
  giới hạn cấu hình Wi-Fi theo Soft AP, HTML escape và client đóng socket.
- Cùng bộ kiểm thử HTTP chạy với AddressSanitizer + UndefinedBehaviorSanitizer:
  PASS, không phát hiện lỗi bộ nhớ/undefined behavior trong các ca đã chạy.
- Ba kernel module build thành công với `W=1` trên header Linux
  `6.12.107+deb13-amd64`: PASS.
- Kiểm tra cú pháp toàn bộ userspace với khai báo giả lập libgpiod 1.x: PASS.
  Đây chỉ là kiểm tra cú pháp, không xác nhận liên kết hay hành vi thư viện thật.
- Biên dịch liên kết ứng dụng với libgpiod thật chưa thực hiện được vì môi
  trường không có header/thư viện libgpiod. Đã biên dịch cú pháp và liên kết
  kiểm tra bằng khai báo giả lập libgpiod 1.x; đây không thay thế thư viện thật.
- Chưa nạp module hoặc chạy ứng dụng trên Raspberry Pi 3B, do đó mọi kiểm thử
  phần cứng trong
  `test_report.md` vẫn là NOT RUN.

## Giới hạn còn phải xác nhận

1. ABI driver dùng `struct gw_btn_event`; cần build lại cả module và ứng dụng
   cùng một phiên bản header trước khi nạp.
2. Kernel API `class_create()` và callback `platform_driver.remove` cần đối
   chiếu đúng phiên bản kernel trên Raspberry Pi.
3. Relay readback phụ thuộc khả năng đọc lại mức GPIO của controller và mạch
   relay; một số mạch có thể cần xác minh điện áp tại chân output bằng đo đạc.
4. HTTP hiện vẫn là HTTP không TLS và Soft AP mặc định không mật khẩu. Chỉ dùng
   trong mạng tin cậy, không chuyển tiếp cổng 8080 ra Internet.
5. `kref` giữ cấu trúc driver sống tới khi file descriptor cuối cùng đóng;
   các thao tác phần cứng sau khi remove bị từ chối. Vẫn cần chạy thử tình huống
   unbind khi FD đang mở trên kernel Raspberry Pi trước khi coi là PASS runtime.
