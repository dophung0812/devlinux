# Test Report — IoT Gateway SmartHome

Fill in actual target-hardware results. Do not mark PASS before running tests
and saving command output, kernel logs and service logs.

| ID | Test | Expected result | Actual result | Status |
|---|---|---|---|---|
| T01 | Load button driver | `/dev/gw_btn` exists | | NOT RUN |
| T02 | Button debounce | One event per valid edge | | NOT RUN |
| T03 | Hold button >=5s | Kernel emits exactly one LONG_PRESS event at >=5s; userspace requests Soft AP | | NOT RUN |
| T04 | LED OFF/ON/BLINK | All three modes work | | NOT RUN |
| T05 | Relay 1..4 | Four channels operate independently | | NOT RUN |
| T06 | First boot without config | Soft AP starts | | NOT RUN |
| T07 | Valid Wi-Fi credentials | Station obtains IPv4 | | NOT RUN |
| T08 | Invalid password | Gateway falls back to Soft AP | | NOT RUN |
| T09 | Reboot | Saved Wi-Fi reconnects | | NOT RUN |
| T10 | HTTP relay control | Four endpoints work | | NOT RUN |
| T11 | TFT Station | SSID and IP are visible | | NOT RUN |
| T12 | TFT Soft AP | AP SSID and address are visible | | NOT RUN |
| T13 | SIGTERM | Threads stop and resources close | | NOT RUN |
| T14 | systemd restart | Service restarts after failure | | NOT RUN |

## Evidence
Paste `dmesg`, `journalctl -u devlinux-gateway.service`, terminal logs and
photos/videos here.

## Kiểm thử bổ sung sau Gate Review

| ID | Tình huống biên | Kết quả mong đợi | Kết quả thực tế | Trạng thái |
|---|---|---|---|---|
| E01 | Nút rung dưới 20ms | Cạnh nhiễu bị loại, không phát LONG_PRESS giả | | NOT RUN |
| E02 | Thả nút trước 5 giây | Hủy lịch delayed work, không phát LONG_PRESS | | NOT RUN |
| E03 | Giữ nút liên tục trên 5 giây | Chỉ phát một LONG_PRESS cho lần nhấn | | NOT RUN |
| E04 | Hàng đợi nút đầy | Không tràn bộ nhớ; có cảnh báo giới hạn tần suất | | NOT RUN |
| E05 | Gỡ LED driver khi đang nháy | Hủy đồng bộ work trước khi nhả GPIO | | NOT RUN |
| E06 | Relay readback sai hoặc lỗi | Thử lại tối đa 3 lần, trả mã lỗi và log relay ID | | NOT RUN |
| E07 | wpa_cli bị treo hoặc bị signal | Bị timeout/thu hồi tiến trình, không rò pipe | | NOT RUN |
| E08 | Client ngắt kết nối khi gửi response | send_all trả lỗi; không tiếp tục ghi phần body | | NOT RUN |
| E09 | HTTP Content-Length trùng/sai/âm/oversize | Từ chối request, không đọc vượt buffer | | NOT RUN |
| E10 | Form URL-encoded sai `%XX` hoặc `%00` | Từ chối dữ liệu đầu vào | | NOT RUN |
| E11 | Shutdown khi worker đang chờ | Worker thoát, main join trước khi đóng FD | | NOT RUN |


## Kết quả kiểm thử trong môi trường phát triển

| ID | Kiểm thử | Kết quả | Trạng thái |
|---|---|---|---|
| T15 | HTTP parser unit tests | Request hợp lệ và các request lỗi được xử lý đúng mã qua socketpair | PASS (unit) |
| T16 | Kernel module build `W=1` | Ba module build thành công trên header Linux 6.12.107 | PASS (build) |
| T17 | Đóng FD sau khi unbind driver | Cần kiểm tra runtime trên Raspberry Pi | NOT RUN |
| T18 | HTML escape SSID | SSID chứa thẻ HTML được mã hóa trước khi trả về trình duyệt | PASS (unit) |
| T19 | Client ngắt kết nối khi gửi HTTP | Không phát sinh SIGPIPE; hàm gửi trả lỗi và dừng | PASS (unit) |
