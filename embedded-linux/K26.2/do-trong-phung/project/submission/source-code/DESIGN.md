# DESIGN.md — Project 1: IoT Gateway SmartHome

**Học viên:** Đỗ Trọng Phụng | **Ngày nộp:** 06/12/2026

---

## 1. Kiến trúc tổng thể

Hệ thống được thiết kế theo mô hình **single-process multi-thread**. Một process chính `gateway_app` chạy trên Raspberry Pi 3B, gồm 5 worker thread hoạt động song song. Các thread giao tiếp thông qua cấu trúc dữ liệu dùng chung `SystemState`, được bảo vệ bởi `state_mutex` và `state_cond`.

### 1.1. Sơ đồ khối

```text
                         Raspberry Pi 3B
                                |
                         systemd service
                                |
                       gateway_app (C)
                                |
              +-----------------+------------------+
              |                                    |
       Shared SystemState                  Resource Manager
       state_mutex + state_cond             main thread
              |                                    |
     +--------+--------+--------+--------+         |
     |        |        |        |        |         |
     v        v        v        v        v         |
   btn     wifi      led     display   webserver   |
  thread  manager   thread   thread    thread      |
          thread                                    |
     |        |        |        |        |          |
     v        v        v        v        v          |
 /dev/gw_btn  Wi-Fi  /dev/gw_led SPI0   TCP:8080   |
 GPIO IRQ   services  GPIO27   ST7789      |       |
              |                            |       |
       +------+-------+             +------+------+
       |              |             |             |
   hostapd       wpa_supplicant  /wifi-config  /relay/N
   dnsmasq       DHCP client          |             |
       |              |              |       relay_fd_mutex
       |              |              |             |
       +--------------+              |       /dev/gw_relay
              |                      |             |
           wlan0              state_mutex     4 GPIO outputs
              |                      |
        Wi-Fi network             state_cond
```

**Luồng dữ liệu giữa các thread:**

```text
1. BUTTON -> SOFT AP

GPIO17 IRQ hai cạnh
    |
Kernel button driver + debounce 20ms
    |
Delayed work kiểm tra giữ nút >= 5 giây
    |
/dev/gw_btn: GW_BTN_EVENT_LONG_PRESS
    |
btn_thread
    |
softap_requested = true
    |
pthread_cond_signal(state_cond)
    |
wifi_manager_thread
    |
Chuyển Station -> Soft AP


2. WEB -> WIFI CONFIGURATION

HTTP POST /wifi-config
    |
Validate SSID/password
    |
state_mutex
    |
wifi_config_pending = true
    |
pthread_cond_signal(state_cond)
    |
wifi_manager_thread
    |
Lưu cấu hình Wi-Fi
    |
Chuyển Soft AP -> Station


3. WEB -> RELAY CONTROL

HTTP POST /relay/N
    |
Validate relay ID và state
    |
relay_fd_mutex
    |
ioctl(/dev/gw_relay)
    |
Nếu thành công
    |
state_mutex
    |
Update relay_state[N-1]


4. SYSTEM STATE -> LED / DISPLAY

wifi_manager_thread
    |
Update SystemState
    |
    +------------------+
    |                  |
 led_thread       display_thread
    |                  |
/dev/gw_led        SPI0 / ST7789
    |                  |
GPIO27             TFT display
```

### 1.2. Mô tả kiến trúc

- `gateway_app` là một tiến trình C duy nhất, được systemd khởi chạy khi Raspberry Pi boot.
- Chương trình gồm 1 main thread và tối đa 5 worker thread.
- Main thread đóng vai trò supervisor: khởi tạo tài nguyên, tạo worker, giám sát hoạt động, tiếp nhận yêu cầu shutdown, join worker và giải phóng tài nguyên.
- Các worker chia sẻ dữ liệu thông qua cấu trúc `SystemState`.
- `state_mutex` bảo vệ toàn bộ dữ liệu dùng chung trong `SystemState`.
- `state_cond` thông báo khi có yêu cầu chuyển đổi Wi-Fi từ button hoặc webserver.
- `relay_fd_mutex` tuần tự hóa các thao tác ioctl trên file descriptor relay dùng chung.
- Không giữ đồng thời `state_mutex` và `relay_fd_mutex`. Hai mutex được sử dụng trong hai critical section riêng biệt để tránh circular wait và deadlock.
- `wifi_manager_thread` là thread duy nhất được phép thực hiện các lệnh hệ thống liên quan đến Wi-Fi.
- Webserver chỉ tiếp nhận request và gửi yêu cầu cho Wi-Fi manager, không trực tiếp thực hiện quá trình kết nối Wi-Fi.
- LED và màn hình chỉ đọc trạng thái hệ thống, không tự ý thay đổi trạng thái Wi-Fi.
- Các driver nút nhấn, LED và relay được truy cập thông qua character device trong `/dev`.
- Màn hình ST7789 sử dụng SPI0 thông qua `/dev/spidev0.0`.
- Main thread là chủ sở hữu các tài nguyên dùng chung như file descriptor, GPIO line handle và display buffer. Worker chỉ mượn tài nguyên trong thời gian hoạt động, không tự ý đóng hoặc giải phóng chúng.
- Khi đọc trạng thái để tạo HTTP response hoặc render TFT, thread lấy snapshot dưới `state_mutex`, sau đó nhả mutex trước khi xử lý dữ liệu hoặc thực hiện I/O. Vì vậy dữ liệu được sử dụng là một bản sao nhất quán tại thời điểm đọc, không truy cập trực tiếp `SystemState` sau khi unlock.

**Nguyên tắc thiết kế:**

1. Mỗi thread đảm nhiệm một nhóm chức năng riêng biệt.
2. Không giữ mutex trong lúc thực hiện I/O có thể block.
3. Không giữ đồng thời `state_mutex` và `relay_fd_mutex`.
4. Chỉ Wi-Fi manager được quyền chuyển đổi chế độ Wi-Fi.
5. Chỉ cập nhật trạng thái phần mềm sau khi thao tác phần cứng thành công.
6. Các thao tác I/O và chuyển đổi Wi-Fi phải có timeout.
7. Main thread chịu trách nhiệm quản lý vòng đời worker và tài nguyên.
8. Khi shutdown, các worker phải kết thúc trước khi main giải phóng tài nguyên.

### 1.3. Cấu trúc dữ liệu dùng chung

```c
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

typedef enum {
    WIFI_DISCONNECTED,
    WIFI_CONNECTING,
    WIFI_CONNECTED,
    WIFI_SOFT_AP
} wifi_state_t;

typedef struct {
    char ssid[33];
    char password[65];
} wifi_request_t;

enum {
    BTN_THREAD_INDEX = 0,
    WIFI_MANAGER_INDEX,
    LED_THREAD_INDEX,
    DISPLAY_THREAD_INDEX,
    WEBSERVER_THREAD_INDEX
};

typedef struct {
    wifi_state_t wifi_state;

    char ssid[33];
    char ip[16];
    char ap_ssid[33];

    int relay_state[4];

    wifi_request_t request_wifi;

    bool wifi_config_pending;
    bool softap_requested;
    bool display_fault;
    bool running;

    struct timespec last_progress[5];

} system_state_t;
```

**Ý nghĩa các trường:**

| Trường | Chức năng |
|---|---|
| `wifi_state` | Trạng thái Wi-Fi hiện tại |
| `ssid` | SSID Wi-Fi Station |
| `ip` | Địa chỉ IPv4 hiện tại |
| `ap_ssid` | SSID của Soft AP |
| `relay_state[4]` | Trạng thái ON/OFF của 4 relay |
| `request_wifi` | Cấu hình Wi-Fi mới nhận từ webserver |
| `wifi_config_pending` | Đánh dấu có yêu cầu cấu hình Wi-Fi mới |
| `softap_requested` | Đánh dấu yêu cầu chuyển sang Soft AP |
| `display_fault` | Đánh dấu TFT lỗi runtime; display thread ngừng render nhưng vẫn duy trì heartbeat |
| `running` | Điều khiển vòng đời các worker |
| `last_progress[5]` | Timestamp theo dõi tiến triển của từng worker |

Mọi thao tác đọc/ghi các trường trong `SystemState` đều phải thực hiện khi đang giữ `state_mutex`.

`running` sử dụng kiểu `bool` thông thường. Signal handler chỉ đặt biến `volatile sig_atomic_t stop_requested`; main thread sẽ xử lý yêu cầu shutdown và cập nhật `running` dưới mutex.

Các buffer chứa password phải được xóa sau khi xử lý xong. Không ghi SSID/password vào syslog hoặc HTTP response.

---

## 2. Danh sách Process/Thread

| Tên | Loại (process/thread) | Vai trò | Tạo lúc nào | Kết thúc lúc nào | Giao tiếp với ai — qua kênh gì |
|---|---|---|---|---|---|
| `gateway_app` | Process | Khởi tạo tài nguyên, tạo và quản lý worker | systemd start | Sau khi toàn bộ worker join và cleanup | Các worker qua `SystemState`, mutex và condition variable |
| `btn_thread` | Thread | Đọc event GPIO, xác định nhấn giữ ≥5 giây | Sau khi mở `btn_fd` | Khi `running=false` | `wifi_manager_thread` qua `softap_requested` và `state_cond` |
| `wifi_manager_thread` | Thread | Quản lý Station/Soft AP, lưu cấu hình Wi-Fi | Sau khi khởi tạo tài nguyên | Sau khi dừng các tiến trình Wi-Fi con | Các thread qua `SystemState`, `state_mutex`, `state_cond` |
| `led_thread` | Thread | Điều khiển LED theo trạng thái Wi-Fi | Sau khi mở `led_fd` | Khi `running=false` | Đọc `wifi_state` qua `state_mutex`, điều khiển `/dev/gw_led` |
| `display_thread` | Thread | Hiển thị SSID/IP trên TFT | Sau khi SPI và GPIO sẵn sàng | Khi `running=false` | Đọc snapshot `SystemState`, ghi dữ liệu qua SPI0 |
| `webserver_thread` | Thread | Nhận HTTP request, cấu hình Wi-Fi và điều khiển relay | Sau khi socket listen thành công | Khi `running=false` | Wi-Fi manager qua `state_cond`; relay driver qua ioctl |

### 2.1. Dữ liệu dùng chung giữa các thread

| Thread | Dữ liệu đọc | Dữ liệu ghi |
|---|---|---|
| `btn_thread` | `running` | `softap_requested` sau event LONG_PRESS từ kernel |
| `wifi_manager_thread` | `softap_requested`, `wifi_config_pending`, `request_wifi`, `running` | `wifi_state`, `ssid`, `ip`, `ap_ssid` |
| `led_thread` | `wifi_state`, `running` | `last_progress` |
| `display_thread` | `wifi_state`, `ssid`, `ip`, `ap_ssid`, `relay_state`, `running` | `last_progress`, `display_fault` |
| `webserver_thread` | `wifi_state`, `relay_state`, `running` | `request_wifi`, `wifi_config_pending`, `relay_state` sau ioctl thành công |

### 2.2. Khởi tạo tài nguyên

Main thread thực hiện theo thứ tự:

1. Cài đặt signal handling cho SIGTERM và SIGINT.
2. Khởi tạo `state_mutex`, `state_cond`, `relay_fd_mutex`.
3. Khởi tạo `SystemState`, đặt `running = true`, `display_enabled = false` và `display_buffer = NULL`.
4. Khởi tạo timestamp ban đầu cho `last_progress[]` bằng `CLOCK_MONOTONIC`.
5. Đọc và kiểm tra file cấu hình Wi-Fi.
6. Mở `/dev/gw_btn`.
7. Mở `/dev/gw_led`.
8. Mở `/dev/gw_relay`.
9. Khởi tạo GPIO DC/RESET cho TFT bằng libgpiod.
10. Mở `/dev/spidev0.0`, cấu hình SPI mode, clock và bits-per-word.
11. Reset TFT và thực hiện chuỗi khởi tạo ST7789.
12. Chỉ khi SPI và GPIO khởi tạo thành công mới cấp phát `display_buffer` và đặt `display_enabled = true`.
13. Tạo TCP socket, bind và listen port 8080.
14. Tạo các worker thread theo thứ tự: `btn_thread`, `wifi_manager_thread`, `led_thread`, `webserver_thread`.
15. Nếu `display_enabled = true`, tạo thêm `display_thread`.

**Timeline bootstrap TFT:**

```text
Main thread
    |
Open GPIO chip
    |
Request GPIO DC/RESET
    |
Open /dev/spidev0.0
    |
Configure SPI
    |
Reset ST7789
    |
Initialize display controller
    |
Allocate display_buffer
    |
display_enabled = true
    |
Create display_thread
```

### 2.3. Quản lý file descriptor

| File descriptor | Người mở | Thread sử dụng | Thời điểm đóng |
|---|---|---|---|
| `btn_fd` | Main | `btn_thread` | Sau khi join |
| `led_fd` | Main | `led_thread` | Sau khi join |
| `relay_fd` | Main | `webserver_thread` | Sau khi join webserver |
| `spi_fd` | Main | `display_thread` nếu `display_enabled`; nếu không thì chỉ main quản lý | Sau khi join `display_thread` nếu đã tạo, hoặc trong cleanup main nếu không tạo |
| `listen_fd` | Main | `webserver_thread` | Sau khi join webserver |

Các FD chỉ được mở một lần lúc startup. Worker không tự ý mở hoặc đóng FD dùng chung. Main chỉ đóng FD sau khi các worker sử dụng FD đó đã kết thúc.

**Quyền sở hữu và vòng đời tài nguyên:**

Main thread là chủ sở hữu duy nhất của các file descriptor và tài nguyên được khởi tạo trong bootstrap.

- `btn_fd`: main mở, `btn_thread` sử dụng, main đóng sau khi join `btn_thread`.
- `led_fd`: main mở, `led_thread` sử dụng, main đóng sau khi join `led_thread`.
- `relay_fd`: main mở, `webserver_thread` sử dụng, main đóng sau khi join `webserver_thread`.
- `spi_fd`: main mở và cấu hình, `display_thread` chỉ mượn để truyền dữ liệu. Main đóng sau khi join `display_thread`.
- `listen_fd`: main mở, `webserver_thread` sử dụng, main đóng sau khi join `webserver_thread`.
- GPIO chip handle và GPIO line handle của TFT do main khởi tạo và quản lý vòng đời. `display_thread` chỉ mượn các handle này trong thời gian hoạt động.
- `display_buffer` do main cấp phát và sở hữu. `display_thread` chỉ sử dụng buffer, không tự ý `free()`.

Nếu TFT không khởi tạo được, main tự giải phóng các tài nguyên SPI/GPIO đã mở một phần. Nếu TFT gặp lỗi trong runtime, main vẫn giữ tài nguyên cho đến khi `display_thread` kết thúc và được join.

Không worker nào được tự ý đóng FD, release GPIO line handle hoặc giải phóng buffer do main sở hữu.

---

## 3. Resource Mapping — GPIO / I2C

Thiết kế sử dụng Raspberry Pi 3B, đánh số GPIO theo BCM và ghi kèm số chân vật lý trên đầu nối 40-pin.

**Lưu ý về phần cứng hiển thị:** Template có dòng OLED SSD1306/I2C làm ví dụ. Phần cứng được lựa chọn trong thiết kế này là TFT ST7789 2.8 inch, độ phân giải 240×320, giao tiếp SPI0; không sử dụng OLED SSD1306/I2C.

| Thiết bị | GPIO pin (dự kiến) | Cách khai báo | Ghi chú |
|---|---|---|---|
| Nút nhấn Smart Config | GPIO17, physical pin 11 | Device Tree overlay | Input, active-low, GPIO IRQ hai cạnh |
| LED trạng thái | GPIO27, physical pin 13 | Device Tree overlay | Output |
| Relay 1 | GPIO5, physical pin 29 | Device Tree overlay | Output, cấu hình polarity |
| Relay 2 | GPIO6, physical pin 31 | Device Tree overlay | Output, cấu hình polarity |
| Relay 3 | GPIO13, physical pin 33 | Device Tree overlay | Output, cấu hình polarity |
| Relay 4 | GPIO16, physical pin 36 | Device Tree overlay | Output, cấu hình polarity |
| TFT SCLK | GPIO11, physical pin 23 | SPI0 Device Tree | SPI clock |
| TFT MOSI | GPIO10, physical pin 19 | SPI0 Device Tree | SPI data |
| TFT CS | GPIO8, physical pin 24 | SPI0 Device Tree | SPI chip select |
| TFT DC | GPIO25, physical pin 22 | Device Tree overlay | Command/Data |
| TFT RESET | GPIO24, physical pin 18 | Device Tree overlay | Reset |
| TFT BLK | GPIO12, physical pin 32 | Device Tree overlay nếu cần | Backlight, tùy module thực tế |

### 3.1. Cấu hình TFT ST7789

- Loại màn hình: ST7789.
- Kích thước: 2.8 inch.
- Độ phân giải: 240×320.
- Giao tiếp: SPI 4-wire.
- SPI controller: SPI0.
- Device node: `/dev/spidev0.0`.
- Pixel format: RGB565.
- SPI mode: Mode 0.
- Bits per word: 8.
- Clock khởi đầu: 8MHz.

`display_thread` sử dụng ioctl để cấu hình SPI mode, tốc độ clock và bits-per-word.

GPIO25 điều khiển DC, GPIO24 điều khiển RESET. Khi gửi command, DC ở mức 0; khi gửi data/pixel, DC ở mức 1.

Dung lượng một frame RGB565:

\[
240 \times 320 \times 2 = 153600\text{ bytes}
\]

Dữ liệu được gửi theo từng chunk tối đa 4096 bytes. Không sử dụng framebuffer `/dev/fb*` trong phương án này.

**Quản lý GPIO DC/RESET:**

GPIO25 (DC) và GPIO24 (RESET) được điều khiển bằng thư viện libgpiod thông qua GPIO character device, không sử dụng sysfs GPIO.

- Main thread mở GPIO chip và request GPIO25, GPIO24 dưới dạng output.
- Main thực hiện trình tự RESET ban đầu trong quá trình bootstrap TFT.
- Sau khi khởi tạo thành công, main truyền các GPIO line handle vào `display_context` cho `display_thread` sử dụng.
- `display_thread` sử dụng GPIO25 để chuyển đổi giữa command và data trong quá trình truyền SPI.
- GPIO24 chỉ được điều khiển trong quá trình reset hoặc recovery nếu thiết kế có hỗ trợ.
- Main giữ quyền sở hữu GPIO chip và line handle; `display_thread` chỉ mượn handle, không được release hoặc đóng chúng.
- Vì chỉ `display_thread` điều khiển DC trong quá trình render thông thường nên không cần thêm mutex riêng cho GPIO DC.
- Main chỉ release GPIO line handle và đóng GPIO chip sau khi `display_thread` đã join.

Phiên bản API libgpiod được lựa chọn phải tương thích với phiên bản thư viện có trong root filesystem của Raspberry Pi. Nếu GPIO character device hoặc libgpiod không khả dụng, TFT được xem là không khởi tạo được và hệ thống chuyển sang phương án fallback LED/UART.

### 3.2. Backlight BLK

Cấu hình `BLK_ENABLED` được xác định theo module TFT thực tế:

- `BLK_ENABLED = 0`: chân BLK nối cố định 3.3V hoặc module tự bật backlight. Không khai báo GPIO12, không yêu cầu `display_thread` điều khiển BLK.
- `BLK_ENABLED = 1`: chân BLK được đưa ra ngoài và nối GPIO12. Chỉ cấu hình khi mức điện áp/dòng phù hợp; `display_thread` bật BLK bằng GPIO output trong bước khởi tạo TFT và giữ bật ở cả Station lẫn Soft AP.
- Không được mặc định GPIO12 đang nối BLK nếu chưa kiểm tra module thực tế.
- Backlight phải hiển thị được ở cả Station và Soft AP vì người dùng cần nhìn SSID để cấu hình.

### 3.3. Lưu ý điện áp

- GPIO Raspberry Pi sử dụng logic 3.3V.
- Không đưa trực tiếp tín hiệu 5V vào GPIO.
- Relay module phải hỗ trợ mức điều khiển 3.3V hoặc có mạch đệm phù hợp.
- Không cấp tải relay trực tiếp từ GPIO.
- Phải xác định relay active-high hay active-low trước khi cấu hình driver.

---

## 4. Thiết kế từng driver char device

### 4.1. Button Driver — `/dev/gw_btn` (P1-M1)

**Chức năng:** Phát hiện thao tác nhấn giữ nút ít nhất 5 giây ngay trong kernel driver. Userspace chỉ nhận sự kiện đã được xác nhận và gửi yêu cầu chuyển Soft AP.

**Phần cứng:**

- GPIO17 cấu hình input.
- Nút nhấn active-low, có điện trở kéo lên 3.3V.
- GPIO được khai báo qua Device Tree overlay, không hardcode trực tiếp trong logic driver.

**Cơ chế hoạt động:**

- Driver đăng ký threaded interrupt theo cả hai cạnh rising/falling.
- Cạnh nhấn hợp lệ: ghi timestamp monotonic, đánh dấu đang nhấn và lên lịch `delayed_work` với thời hạn 5 giây.
- Cạnh thả hợp lệ: xóa trạng thái đang nhấn và hủy lịch delayed work không đồng bộ. Callback vẫn kiểm tra lại trạng thái dưới `spinlock` trước khi phát sự kiện nên không phát nhầm khi nút đã được thả.
- Khi hết 5 giây, callback kiểm tra nút vẫn đang nhấn, chưa phát sự kiện trước đó và không ở trạng thái remove; nếu thỏa mãn, phát đúng một `GW_BTN_EVENT_LONG_PRESS`.
- Interrupt handler không thực hiện xử lý nặng hoặc sleep. Việc đọc GPIO có thể sleep nằm trong threaded IRQ; việc xác nhận thời gian nằm trong workqueue.
- `spinlock_t state_lock` bảo vệ `last_ns`, `last_level`, `press_ns`, `pressed`, `long_press_sent` và `removing`. FIFO có spinlock riêng để tách biệt đồng bộ trạng thái và đồng bộ hàng đợi.
- Debounce 20ms: event có timestamp lùi hoặc cách event hợp lệ trước dưới 20ms bị loại bỏ; event bị loại không cập nhật mốc hợp lệ.
- Hàng đợi event có giới hạn. Khi đầy, driver ghi cảnh báo giới hạn tần suất và bỏ event mới, không ghi tràn bộ nhớ.
- Khi remove, driver đánh dấu `removing`, giải phóng IRQ, gọi `cancel_delayed_work_sync()` và đánh thức tiến trình đang chờ trước khi tài nguyên GPIO được giải phóng.

**Các thao tác:**

- `open()`: mở character device.
- `read()`: trả về event gồm loại sự kiện, mức GPIO và timestamp monotonic. `read()` hỗ trợ `O_NONBLOCK`, trả `-EAGAIN` khi chưa có event; trả 0 khi thiết bị đang remove.
- `poll()`: báo `POLLIN` khi có event; báo `POLLHUP/POLLERR` khi thiết bị đang remove.
- `write()`: không sử dụng.
- `ioctl()`: không bắt buộc trong phiên bản này.

**ABI event:**

- `GW_BTN_EVENT_PRESS = 1`: cạnh nhấn hợp lệ.
- `GW_BTN_EVENT_RELEASE = 2`: cạnh thả hợp lệ.
- `GW_BTN_EVENT_LONG_PRESS = 3`: kernel xác nhận đã giữ nút ít nhất 5 giây.

**Pseudocode kernel:**

```c
if (valid_press_edge) {
    pressed = true;
    press_ns = ktime_get_ns();
    long_press_sent = false;
    schedule_delayed_work(&long_press_work, msecs_to_jiffies(5000));
}

if (valid_release_edge) {
    pressed = false;
    cancel_delayed_work(&long_press_work);
}

/* delayed_work callback */
if (pressed && !long_press_sent && !removing) {
    long_press_sent = true;
    enqueue_event(GW_BTN_EVENT_LONG_PRESS);
}
```

**Userspace `btn_thread`:**

- Không tự đo khoảng thời gian giữa PRESS và RELEASE.
- Chỉ nhận `GW_BTN_EVENT_LONG_PRESS`, sau đó đặt `softap_requested = true` dưới `state_mutex` và phát `state_cond`.
- Bỏ qua PRESS/RELEASE thông thường; không phát yêu cầu lặp cho một lần nhấn giữ.

### 4.2. LED Driver — `/dev/gw_led` (P1-M2)

GPIO27 được cấu hình output và khai báo qua Device Tree overlay.

Driver hỗ trợ 3 trạng thái:

| Mode | Hoạt động |
|---|---|
| `LED_OFF` | Tắt LED |
| `LED_ON` | Sáng liên tục |
| `LED_BLINK` | Nháy chu kỳ 500ms |

Trong chế độ BLINK:

- ON: 250ms.
- OFF: 250ms.

Driver sử dụng delayed work/workqueue hoặc timer để tạo nhịp nháy, không sử dụng busy-wait.

**Các thao tác:**

- `open()`: mở character device.
- `write()`: nhận mode `LED_OFF`, `LED_ON`, `LED_BLINK`.
- `read()`: không bắt buộc.
- `ioctl()`: không bắt buộc trong phiên bản thiết kế này.

Khi nhận mode mới, driver phải hủy lịch nháy cũ trước khi áp dụng trạng thái mới.

**Ánh xạ trạng thái Wi-Fi sang LED:**

| Wi-Fi state | LED mode |
|---|---|
| `WIFI_CONNECTING` | `LED_BLINK` |
| `WIFI_CONNECTED` | `LED_ON` |
| `WIFI_DISCONNECTED` | `LED_OFF` |
| `WIFI_SOFT_AP` | `LED_OFF` |

`led_thread` kiểm tra trạng thái mỗi 100ms và chỉ gửi lệnh xuống driver khi mode thay đổi.

### 4.3. Relay Driver — `/dev/gw_relay` (P1-M3)

Driver quản lý độc lập 4 GPIO:

- GPIO5: Relay 1.
- GPIO6: Relay 2.
- GPIO13: Relay 3.
- GPIO16: Relay 4.

Các GPIO được khai báo qua Device Tree overlay, không hardcode trong logic driver.

Driver cung cấp ioctl API:

```c
#define GW_RELAY_IOC_SET \
    _IOW('R', 1, struct relay_ioctl_data)

#define GW_RELAY_IOC_GET \
    _IOWR('R', 2, struct relay_ioctl_data)

struct relay_ioctl_data {
    __u32 id;
    __u32 state;
};
```

Quy ước:

| Parameter | Giá trị |
|---|---|
| Relay ID | 1–4 |
| OFF | 0 |
| ON | 1 |

**Các thao tác:**

- `open()`: mở character device.
- `release()`: đóng character device.
- `read()`: không bắt buộc.
- `write()`: không sử dụng.
- `ioctl()`: nhận lệnh SET/GET trạng thái relay.

**Xử lý ioctl:**

1. Nhận ioctl request.
2. Kiểm tra relay ID.
3. Kiểm tra state.
4. Ánh xạ ID tới GPIO tương ứng.
5. Chuyển logical ON/OFF thành mức điện vật lý theo polarity.
6. Cập nhật GPIO.
7. Trả kết quả cho userspace.

Nếu ID hoặc state không hợp lệ, driver trả `-EINVAL`. Nếu thao tác GPIO hoặc thiết bị gặp lỗi phần cứng, driver trả mã lỗi phù hợp (ví dụ `-EIO`) thay vì báo thành công.

**Cấu hình polarity relay:**

Polarity của relay được xác định theo module relay thực tế, không mặc định tất cả module đều active-high.

- Nếu relay active-high, khai báo GPIO với `GPIO_ACTIVE_HIGH`.
- Nếu relay active-low, khai báo GPIO với `GPIO_ACTIVE_LOW`.
- Driver sử dụng GPIO descriptor API với giá trị logic ON/OFF, ví dụ `gpiod_set_value_cansleep()`.
- Với `GPIO_ACTIVE_HIGH`, logical ON tương ứng mức điện vật lý HIGH.
- Với `GPIO_ACTIVE_LOW`, logical ON tương ứng mức điện vật lý LOW.
- Logical OFF tương ứng mức điện vật lý ngược lại.

Nhờ sử dụng logical GPIO value, userspace chỉ cần gửi ON hoặc OFF mà không phải tự đảo mức GPIO theo polarity.

Trước khi triển khai, cần kiểm tra datasheet hoặc đo thử module relay để xác định mức kích hoạt thực tế. Nếu polarity không đúng, điều chỉnh thuộc tính GPIO trong Device Tree overlay, không thêm logic đảo mức vào webserver.

**Yêu cầu an toàn:**

- Mỗi relay có trạng thái độc lập.
- Không làm thay đổi trạng thái relay khác.
- Khởi tạo tất cả relay ở trạng thái logical OFF.
- Polarity được cấu hình theo module relay thực tế.
- Webserver chỉ cập nhật `relay_state[]` sau khi ioctl thành công.

### 4.4. Display — TFT ST7789 2.8 inch (P1-M7)

- Màn hình sử dụng độ phân giải 240×320, giao tiếp SPI 4-wire.
- Sử dụng SPI0 của Raspberry Pi: SCLK = GPIO11, MOSI = GPIO10, CS = GPIO8.
- GPIO25 điều khiển DC; GPIO24 điều khiển RESET.
- GPIO12 chỉ điều khiển BLK khi `BLK_ENABLED = 1` và module thực tế có chân BLK tương thích mức logic 3.3V.
- Userspace `display_thread` sử dụng `/dev/spidev0.0`, được main mở và cấu hình SPI bằng ioctl trước khi tạo thread.
- Khi gửi command, kéo DC xuống mức 0; khi gửi dữ liệu hoặc pixel, kéo DC lên mức 1.
- RESET được điều khiển theo trình tự khởi tạo của ST7789.
- Sau khi khởi tạo controller, thiết lập vùng ghi và gửi dữ liệu pixel RGB565.
- Không sử dụng framebuffer `/dev/fb*` trong phương án này.

**Nội dung hiển thị:**

Station:

```text
Wi-Fi Connected
SSID: <wifi_ssid>
IP: 192.168.x.x
```

Soft AP:

```text
Smart Config
Connect to:
<ap_ssid>
192.168.4.1:8080
```

- Font bitmap 16px cho tiêu đề.
- Font bitmap 12px cho SSID/IP.
- Snapshot trạng thái mỗi 200ms.
- Chỉ redraw khi nội dung thay đổi để giảm SPI traffic.
- `display_thread` chỉ được tạo khi `display_enabled = true`; buffer chỉ tồn tại trong trường hợp này.
- Nếu màn hình lỗi trong runtime, `display_thread` khóa `state_mutex`, đặt `display_fault = true`, cập nhật `last_progress`, unlock, ghi log và ngừng gửi SPI. Thread tiếp tục vòng lặp heartbeat nhẹ cho đến khi shutdown để watchdog không nhầm lỗi TFT với worker bị treo; buffer vẫn do main sở hữu và chỉ được giải phóng sau khi join thread.
- Nếu màn hình lỗi ngay trong bootstrap, không tạo thread, không cấp phát buffer và tiếp tục vận hành gateway bằng LED/UART.

**Quyền sở hữu display resource:**

Sử dụng cấu trúc context để truyền tài nguyên hiển thị cho `display_thread`:

```c
typedef struct {
    int spi_fd;
    void *display_buffer;
    size_t buffer_size;

    /* GPIO handles managed by main */
    struct gpiod_line *dc_line;
    struct gpiod_line *reset_line;
    struct gpiod_line *blk_line;
} display_context_t;
```

---

## 5. Luồng Smart Config (Soft AP)

### 5.1. Khởi động gateway

1. systemd khởi chạy `gateway_app`.
2. Main khởi tạo mutex, condition variable và các file descriptor.
3. Đọc file cấu hình Wi-Fi đã lưu.
4. Kiểm tra magic, version, độ dài trường và CRC32.
5. Nếu cấu hình hợp lệ, đặt trạng thái `WIFI_CONNECTING`.
6. Nếu chưa có cấu hình hoặc cấu hình lỗi, yêu cầu khởi động Soft AP.
7. `wifi_manager_thread` thực hiện bootstrap Wi-Fi.
8. Nếu kết nối Station thành công, dưới `state_mutex` cập nhật SSID/IP, đặt `WIFI_CONNECTED` và gọi `clock_gettime(CLOCK_MONOTONIC, &state.last_progress[WIFI_MANAGER_INDEX])`; sau đó unlock để LED/display đọc trạng thái mới.
9. Nếu kết nối thất bại, đặt `WIFI_DISCONNECTED` dưới `state_mutex`, cập nhật `last_progress[WIFI_MANAGER_INDEX]`, rồi cleanup Station và chuyển sang Soft AP. Chỉ đặt `WIFI_SOFT_AP` sau khi hostapd và dnsmasq đã khởi động thành công.

LED và màn hình được cập nhật theo trạng thái thực tế:

- Connecting: LED nháy 500ms.
- Connected: LED sáng liên tục.
- Disconnected/Soft AP: LED tắt.

### 5.2. Chuyển Station → Soft AP

Khi người dùng giữ nút ít nhất 5 giây:

1. GPIO17 phát sinh interrupt theo cạnh.
2. Kernel driver debounce 20ms và ghi nhận cạnh nhấn hợp lệ.
3. Kernel lên lịch `delayed_work` 5 giây; callback xác nhận nút vẫn đang nhấn dưới `spinlock`.
4. Nếu vẫn nhấn đủ 5 giây, driver phát `GW_BTN_EVENT_LONG_PRESS` đúng một lần qua `/dev/gw_btn`.
5. `btn_thread` nhận event đã xác nhận, đặt `softap_requested = true` dưới `state_mutex`.
6. Gửi tín hiệu qua `state_cond`.
7. `wifi_manager_thread` thức dậy và xử lý yêu cầu.
7. Dừng `wpa_supplicant@wlan0`.
8. Xác nhận service đã dừng.
9. Xóa cấu hình IP Station cũ nếu cần.
10. Gán địa chỉ `192.168.4.1/24` cho `wlan0`.
11. Khởi động `hostapd`.
12. Kiểm tra `hostapd` active.
13. Khởi động `dnsmasq`.
14. Kiểm tra `dnsmasq` active.
15. Sau khi cả hostapd và dnsmasq active, khóa `state_mutex`, cập nhật `wifi_state = WIFI_SOFT_AP` và `last_progress[WIFI_MANAGER_INDEX]` bằng `clock_gettime(CLOCK_MONOTONIC, ...)`, sau đó unlock. Nếu một service không khởi động được, giữ `WIFI_DISCONNECTED`, ghi log và không quảng bá trạng thái Soft AP sẵn sàng.

SSID được tạo theo device ID, lấy từ 4 byte cuối của MAC address wlan0.

Ví dụ:

```text
DevLinux_GW_a1b2c3d4
```

Mẫu cấu hình hostapd:

```ini
interface=wlan0
driver=nl80211
ssid=DevLinux_GW_<device_id>
hw_mode=g
channel=6
auth_algs=1
wpa=0
```

Mẫu cấu hình dnsmasq:

```ini
interface=wlan0
dhcp-range=192.168.4.2,192.168.4.20,255.255.255.0,24h
```

Người dùng kết nối vào Soft AP và truy cập:

```text
http://192.168.4.1:8080
```

### 5.3. Chuyển Soft AP → Station

Khi nhận `POST /wifi-config`:

1. Webserver kiểm tra SSID/password.
2. Gửi request vào `SystemState`.
3. Đánh thức `wifi_manager_thread`.
4. Dừng `hostapd`.
5. Dừng `dnsmasq`.
6. Xác nhận hai service đã dừng.
7. Lưu cấu hình Wi-Fi.
8. Khởi động `wpa_supplicant@wlan0`.
9. Yêu cầu DHCP client lấy IPv4.
10. Kiểm tra trạng thái kết nối.
11. Nếu thành công, cập nhật `WIFI_CONNECTED`.
12. Nếu thất bại, cleanup Station và quay lại Soft AP.

Điều kiện xác nhận Station thành công:

- `wpa_state=COMPLETED`.
- Interface `wlan0` có IPv4 hợp lệ.
- DHCP hoàn thành.

Không chỉ dựa vào `wpa_state=COMPLETED`, vì thiết bị có thể đã association nhưng chưa nhận được IP.

### 5.4. Timeout và xử lý lỗi Wi-Fi

Sử dụng `CLOCK_MONOTONIC` kết hợp `timerfd` và `poll()` để kiểm soát timeout.

| Hoạt động | Timeout |
|---|---:|
| Khởi động hostapd | 10 giây |
| Khởi động dnsmasq | 10 giây |
| Kết nối Station và lấy DHCP | 20 giây |
| Chờ tiến trình con dừng | 2 giây |
| Chu kỳ kiểm tra shutdown | Tối đa 500ms |

**Cơ chế xử lý:**

- Nếu hostapd/dnsmasq không active đúng hạn, cleanup và retry tối đa 2 lần.
- Nếu Station không có kết nối hoặc IP trước deadline 20 giây, đặt `WIFI_DISCONNECTED` dưới `state_mutex` và cập nhật `last_progress`, sau đó dừng Station và chuyển lại Soft AP. Chỉ sau khi hostapd và dnsmasq active mới đặt `WIFI_SOFT_AP`; nếu khởi tạo AP thất bại thì giữ `WIFI_DISCONNECTED` và ghi lỗi.
- Không để hostapd và wpa_supplicant cùng hoạt động trên wlan0.
- Mọi tiến trình con được quản lý bằng `fork()` + `execvp()`.
- Dùng `waitpid()` để kiểm tra exit status và reap tiến trình con.
- Không sử dụng `system()` trong các thao tác cần kiểm tra kết quả.

Khi shutdown:

- Gửi SIGTERM cho tiến trình con.
- Chờ tối đa 2 giây.
- Nếu chưa dừng, gửi SIGKILL.
- Gọi `waitpid()` để thu hồi tiến trình.

### 5.5. Vòng lặp xử lý request của Wi-Fi manager

Wi-Fi manager thực hiện bootstrap một lần khi khởi động, sau đó đi vào vòng chờ request.

```c
/* Bootstrap */
if (load_wifi_config(&boot_cfg) == 0) {
    set_wifi_state(WIFI_CONNECTING);

    if (connect_station_with_deadline(&boot_cfg, 20) == 0) {
        update_station_info_and_state(WIFI_CONNECTED);
    } else {
        set_wifi_state(WIFI_DISCONNECTED);
        switch_to_softap_with_deadline();
    }
} else {
    set_wifi_state(WIFI_DISCONNECTED);
    switch_to_softap_with_deadline();
}

secure_zero(&boot_cfg, sizeof(boot_cfg));

/* Runtime request loop */
for (;;) {
    wifi_request_t req = {0};
    bool do_softap = false;
    bool do_wifi_config = false;

    pthread_mutex_lock(&state_mutex);

    while (state.running &&
           !state.softap_requested &&
           !state.wifi_config_pending) {
        struct timespec wake_at;
        clock_gettime(CLOCK_MONOTONIC, &wake_at);
        wake_at.tv_sec += 5;
        pthread_cond_timedwait(&state_cond, &state_mutex, &wake_at);
        clock_gettime(CLOCK_MONOTONIC,
                      &state.last_progress[WIFI_MANAGER_INDEX]);
    }

    if (!state.running) {
        pthread_mutex_unlock(&state_mutex);
        break;
    }

    do_softap = state.softap_requested;
    state.softap_requested = false;

    if (state.wifi_config_pending) {
        req = state.request_wifi;

        secure_zero(&state.request_wifi,
                    sizeof(state.request_wifi));

        state.wifi_config_pending = false;
        do_wifi_config = true;
    }

    pthread_mutex_unlock(&state_mutex);

    if (do_softap) {
        switch_to_softap_with_deadline();
    } else if (do_wifi_config) {
        int connect_result = switch_to_station_with_deadline(&req);

        if (connect_result == 0) {
            update_station_info_and_state(WIFI_CONNECTED);
        } else {
            pthread_mutex_lock(&state_mutex);
            state.wifi_state = WIFI_DISCONNECTED;
            clock_gettime(CLOCK_MONOTONIC,
                          &state.last_progress[WIFI_MANAGER_INDEX]);
            pthread_mutex_unlock(&state_mutex);

            /* Cleanup Station, then return to Soft AP. */
            switch_to_softap_with_deadline();
        }

        secure_zero(&req, sizeof(req));
    }
}
```

**Xử lý trạng thái khi Station thất bại:**

Khi `switch_to_station_with_deadline()` trả về mã lỗi do sai password, lỗi association hoặc DHCP timeout:

1. Wi-Fi manager khóa `state_mutex`.
2. Đặt `wifi_state = WIFI_DISCONNECTED`.
3. Cập nhật `last_progress[WIFI_MANAGER_INDEX]` bằng `CLOCK_MONOTONIC`.
4. Unlock `state_mutex`.
5. Cleanup các service và cấu hình Station đang hoạt động.
6. Gọi `switch_to_softap_with_deadline()` để chuyển về Soft AP.
7. Chỉ sau khi hostapd và dnsmasq đã active thành công mới đặt `wifi_state = WIFI_SOFT_AP`.

Như vậy LED và display có thể phản ánh trạng thái DISCONNECTED trong giai đoạn cleanup Station. Không đặt `WIFI_SOFT_AP` trước khi AP thực sự sẵn sàng.

Wi-Fi manager là thread duy nhất thực hiện các bước chuyển đổi này. Webserver chỉ gửi request và không tự ý thay đổi trạng thái Wi-Fi.

`set_wifi_state()` khóa `state_mutex`, cập nhật `wifi_state`, cập nhật `last_progress[WIFI_MANAGER_INDEX]` bằng `clock_gettime(CLOCK_MONOTONIC, ...)`, rồi unlock. `update_station_info_and_state(WIFI_CONNECTED)` lấy SSID/IP thực tế từ interface trước, sau đó cập nhật SSID, IP và trạng thái trong cùng một critical section.

`switch_to_station_with_deadline()` đặt `WIFI_CONNECTING` trước khi bắt đầu chuyển đổi và trả `0` chỉ khi `wpa_state=COMPLETED` cùng IPv4 hợp lệ; trả mã lỗi khi lệnh service, association hoặc DHCP thất bại/timeout. Wi-Fi manager là nơi duy nhất quyết định fallback. Khi fallback, trạng thái được cập nhật theo thứ tự `WIFI_DISCONNECTED` trong lúc cleanup Station, rồi `WIFI_SOFT_AP` sau khi AP sẵn sàng. Mỗi lần hoàn tất một bước tiến triển hoặc chuyển trạng thái đều cập nhật `last_progress[WIFI_MANAGER_INDEX]` dưới `state_mutex`.

**Chính sách ưu tiên request:**

- Nếu đồng thời có yêu cầu Soft AP và Wi-Fi config, ưu tiên Soft AP.
- Yêu cầu Wi-Fi config được giữ lại cho vòng xử lý kế tiếp.
- Nếu có nhiều POST `/wifi-config` trước khi manager lấy request, sử dụng chính sách last request wins.
- Không xóa request chưa được xử lý.
- Không giữ `state_mutex` trong lúc thực hiện các lệnh hệ thống hoặc chờ Wi-Fi.

### 5.6. Lưu và tự kết nối lại Wi-Fi (P1-M6)

File cấu hình:

```text
/etc/devlinux/wifi.conf
```

Quyền truy cập:

```text
0600
```

Cấu trúc dữ liệu:

```c
struct wifi_config_file {
    uint32_t magic;
    uint16_t version;
    uint16_t data_len;

    char ssid[33];
    char password[65];

    uint32_t crc32;
};
```

| Trường | Chức năng |
|---|---|
| `magic` | Nhận diện file cấu hình hợp lệ |
| `version` | Phiên bản định dạng |
| `data_len` | Độ dài dữ liệu |
| `ssid` | Tên Wi-Fi |
| `password` | Mật khẩu Wi-Fi |
| `crc32` | Kiểm tra corruption |

Giá trị magic:

```c
#define WIFI_CONFIG_MAGIC 0x47575431
```

**Quy trình ghi file:**

1. So sánh cấu hình mới với cấu hình cũ.
2. Nếu không thay đổi, không ghi lại để giảm write wear trên SD card.
3. Tạo file tạm cùng filesystem.
4. Đặt permission 0600.
5. Ghi đầy đủ cấu trúc dữ liệu.
6. Gọi `fsync(temp_fd)`.
7. Đóng file tạm.
8. `rename()` file tạm thành file chính.
9. Mở thư mục cha và gọi `fsync(dir_fd)`.
10. Chỉ xác nhận lưu thành công khi các bước trên hoàn tất.

**Quy trình kiểm tra lúc boot:**

1. Đọc file cấu hình.
2. Kiểm tra magic.
3. Kiểm tra version.
4. Kiểm tra data length.
5. Kiểm tra null terminator.
6. Tính và kiểm tra CRC32.
7. Nếu hợp lệ, sử dụng cấu hình.
8. Nếu không hợp lệ, backup file lỗi và chuyển sang Soft AP.

File backup:

```text
/etc/devlinux/wifi.conf.bak
```

Nếu backup cũ tồn tại, đổi tên thành `.bak.1` trước khi lưu bản mới nhất.

CRC32 chỉ phát hiện corruption ngoài ý muốn, không phải phương pháp mã hóa password. File vẫn cần permission 0600 và quyền truy cập root.

---

## 6. Thiết kế Webserver

### 6.1. Giao thức và cách triển khai

- HTTP thô trên TCP socket bằng C.
- Không sử dụng Flask, Express hoặc framework web.
- Bind port `8080`.
- Listen và accept tuần tự.
- Bind `0.0.0.0:8080` để truy cập qua Soft AP và Station.
- Mỗi response gồm status line, header và body.
- Có `Content-Length` và `Connection: close`.

Webserver sử dụng `poll()` để kiểm tra listen socket, timeout 500ms nhằm đảm bảo thread có thể thoát khi shutdown.

**Giới hạn request:**

| Thành phần | Giới hạn |
|---|---:|
| HTTP header | 2048 bytes |
| HTTP body | 4096 bytes |
| SSID | 1–32 bytes |
| Password | Tối đa 64 bytes |
| Timeout mỗi lần đọc | 2 giây |
| Tổng thời gian request | 5 giây |

### 6.2. HTTP parser

Parser thực hiện:

1. Đọc request line.
2. Tách METHOD và PATH.
3. Đọc header.
4. Xác định `Content-Length`.
5. Đọc đủ body qua nhiều lần `recv()`.
6. Decode URL-encoded form.
7. Validate dữ liệu.
8. Trả response phù hợp.

Đối với `application/x-www-form-urlencoded`:

- Tách các trường bằng `&`.
- Tách key/value bằng `=`.
- Decode `%XX`.
- Decode `+` thành khoảng trắng.

Các mã HTTP:

| Status | Ý nghĩa |
|---|---|
| `200 OK` | Request thành công |
| `400 Bad Request` | Request sai định dạng |
| `404 Not Found` | Endpoint không tồn tại |
| `413 Payload Too Large` | Body vượt giới hạn |
| `500 Internal Server Error` | Lỗi thao tác driver hoặc xử lý nội bộ |

### 6.3. Danh sách endpoint

| Method | Endpoint | Chế độ | Chức năng |
|---|---|---|---|
| GET | `/` | Soft AP | Hiển thị form cấu hình Wi-Fi |
| POST | `/wifi-config` | Soft AP | Gửi cấu hình Wi-Fi mới |
| GET | `/` | Station | Hiển thị trạng thái 4 relay |
| POST | `/relay/1` | Station | Điều khiển relay 1 |
| POST | `/relay/2` | Station | Điều khiển relay 2 |
| POST | `/relay/3` | Station | Điều khiển relay 3 |
| POST | `/relay/4` | Station | Điều khiển relay 4 |

Body relay:

```text
state=on
```

hoặc:

```text
state=off
```

### 6.4. Giao tiếp với Wi-Fi manager

Khi nhận `POST /wifi-config`:

1. Validate SSID/password.
2. Khóa `state_mutex`.
3. Copy dữ liệu vào `state.request_wifi`.
4. Đặt `wifi_config_pending = true`.
5. Gọi `pthread_cond_signal()`.
6. Unlock mutex.
7. Trả HTTP response thông báo đang xử lý.

Webserver không gọi `systemctl`, không tự khởi động wpa_supplicant và không chờ quá trình kết nối Wi-Fi.

### 6.5. Giao tiếp với relay driver

Main mở `/dev/gw_relay` đúng một lần lúc startup và giữ FD trong suốt vòng đời ứng dụng.

Khi nhận request điều khiển relay:

```text
HTTP POST /relay/N
        |
Validate ID và state
        |
Lock relay_fd_mutex
        |
ioctl(relay_fd, GW_RELAY_IOC_SET, ...)
        |
Unlock relay_fd_mutex
        |
Nếu ioctl thành công
        |
Lock state_mutex
        |
Update relay_state[N-1]
        |
Unlock state_mutex
```

### 6.6. HTML giao diện

**Soft AP — Form cấu hình Wi-Fi**

```html
<form method="POST" action="/wifi-config">
  <label>Wi-Fi SSID</label>
  <input name="ssid" maxlength="32" required>

  <label>Password</label>
  <input name="password" type="password" maxlength="64">

  <button type="submit">OK</button>
</form>
```

**Station — Điều khiển relay**

```html
<form method="POST" action="/relay/1">
  <select name="state">
    <option value="on">ON</option>
    <option value="off">OFF</option>
  </select>

  <button type="submit">Relay 1</button>
</form>
```

Tạo tương tự cho relay 2, 3 và 4.

HTML được nhúng dưới dạng hằng chuỗi C, không cần file HTML riêng hoặc template engine.

Không phản hồi password về trình duyệt và không ghi password vào log.

---

## 7. Đồng bộ hoá & Race Condition

### 7.1. Bảng dữ liệu dùng chung

| Dữ liệu/tài nguyên dùng chung | Thread truy cập | Cách đồng bộ |
|---|---|---|
| `wifi_state` | `wifi_manager_thread` ghi; LED/display/web đọc | `state_mutex` |
| `ssid`, `ip`, `ap_ssid` | `wifi_manager_thread` ghi; display/web đọc | `state_mutex`; đọc bằng snapshot |
| `relay_state[4]` | Web ghi sau ioctl thành công; display đọc | `state_mutex` |
| `softap_requested` | Button ghi; Wi-Fi manager đọc | `state_mutex` + `state_cond` |
| `wifi_config_pending` | Web ghi; Wi-Fi manager đọc | `state_mutex` + `state_cond` |
| `request_wifi` | Web ghi; Wi-Fi manager đọc | `state_mutex` |
| `running` | Main ghi; worker đọc | `state_mutex` |
| `relay_fd` | Main mở; web sử dụng | `relay_fd_mutex` |
| Wi-Fi services | Wi-Fi manager | Single-thread ownership |

### 7.2. Quy tắc đồng bộ

1. Không đọc hoặc ghi dữ liệu dùng chung nếu chưa khóa `state_mutex`.
2. Khi cần hiển thị hoặc gửi HTTP response, copy snapshot vào biến cục bộ rồi unlock mutex.
3. Không giữ mutex khi gọi lệnh hệ thống, chờ Wi-Fi, đọc/ghi socket hoặc thao tác phần cứng có thể block.
4. Tất cả `pthread_cond_wait()` và `pthread_cond_timedwait()` phải nằm trong vòng `while` kiểm tra predicate để xử lý spurious wakeup và timeout.
5. Không gọi mutex, cấp phát bộ nhớ hoặc hàm có thể block trong interrupt handler.
6. Mọi ioctl trên `relay_fd` được bảo vệ bởi `relay_fd_mutex`.
7. Không cập nhật `relay_state[]` trước khi ioctl thành công.
8. Không đóng FD khi worker còn sử dụng.
9. Main là chủ sở hữu tài nguyên; worker chỉ mượn tài nguyên trong thời gian hoạt động.
10. Không giữ đồng thời `state_mutex` và `relay_fd_mutex`.

**Snapshot để tránh TOCTOU:**

Webserver không kiểm tra `wifi_state` rồi tiếp tục đọc trực tiếp `SystemState` sau khi nhả mutex. Nó khóa `state_mutex`, copy `wifi_state`, `ssid`, `ip` và `relay_state[4]` vào biến cục bộ, rồi unlock. Việc tạo HTTP response dựa trên snapshot đó.

`display_thread` cũng copy `wifi_state`, `ssid`, `ip`, `ap_ssid` và `relay_state[4]` vào `display_snapshot` trong một critical section. Sau khi unlock, thread mới so sánh nội dung và ghi SPI.

Snapshot là ảnh chụp nhất quán tại một thời điểm. Nếu trạng thái thay đổi ngay sau unlock, request/render kế tiếp sẽ lấy snapshot mới; không giữ mutex xuyên suốt I/O.

```c
typedef struct {
    wifi_state_t wifi_state;
    char ssid[33];
    char ip[16];
    char ap_ssid[33];
    int relay_state[4];
} system_snapshot_t;

system_snapshot_t snapshot;

pthread_mutex_lock(&state_mutex);

snapshot.wifi_state = state.wifi_state;

memcpy(snapshot.ssid, state.ssid, sizeof(snapshot.ssid));
memcpy(snapshot.ip, state.ip, sizeof(snapshot.ip));
memcpy(snapshot.ap_ssid, state.ap_ssid, sizeof(snapshot.ap_ssid));

memcpy(snapshot.relay_state, state.relay_state,
       sizeof(snapshot.relay_state));

pthread_mutex_unlock(&state_mutex);

/* Build HTTP response or render snapshot; do not read state here. */
```

### 7.3. Sử dụng condition variable

```c
pthread_mutex_lock(&state_mutex);

while (state.running &&
       !state.softap_requested &&
       !state.wifi_config_pending) {

    struct timespec wake_at;
    clock_gettime(CLOCK_MONOTONIC, &wake_at);
    wake_at.tv_sec += 5;
    pthread_cond_timedwait(&state_cond, &state_mutex, &wake_at);
    clock_gettime(CLOCK_MONOTONIC,
                  &state.last_progress[WIFI_MANAGER_INDEX]);
}

if (!state.running) {
    pthread_mutex_unlock(&state_mutex);
    return NULL;
}

/* Copy request vào biến local */

pthread_mutex_unlock(&state_mutex);

/* Xử lý request sau khi unlock */
```

`pthread_cond_timedwait()` tự động nhả mutex khi chờ và khóa lại mutex trước khi trả về. Condition variable được khởi tạo với clock `CLOCK_MONOTONIC` bằng `pthread_condattr_setclock()` để deadline cùng hệ thời gian với watchdog. Timeout 5 giây giúp Wi-Fi manager cập nhật heartbeat kể cả khi không có request.

Do đó, luôn kiểm tra lại điều kiện trong `while`, không sử dụng `if` đơn lẻ.

### 7.4. Bảo vệ relay file descriptor

- `relay_fd` chỉ được main mở một lần lúc startup.
- `webserver_thread` là worker duy nhất sử dụng `relay_fd` trong thiết kế hiện tại.
- Mọi ioctl được tuần tự hóa bởi `relay_fd_mutex`.
- Main chỉ đóng FD sau khi `webserver_thread` đã join.
- Không cho phép worker khác tự mở hoặc đóng FD.
- Driver kernel vẫn phải có cơ chế bảo vệ GPIO nội bộ; mutex userspace không thay thế việc đồng bộ bên trong driver.

**Quy tắc sử dụng mutex:**

Không giữ đồng thời `state_mutex` và `relay_fd_mutex`.

Khi điều khiển relay, webserver thực hiện ioctl trong critical section của `relay_fd_mutex`, sau đó nhả mutex. Chỉ khi ioctl thành công mới khóa `state_mutex` để cập nhật trạng thái phần mềm.

Cách tổ chức này bảo đảm không giữ `state_mutex` trong lúc thao tác phần cứng và không tạo circular wait giữa hai mutex.

### 7.5. Watchdog

Main thread đóng vai trò supervisor, không cần tạo thêm watchdog thread thứ sáu.

Ngay sau khi khởi tạo `SystemState`, main lấy `CLOCK_MONOTONIC` và khởi tạo các `last_progress[i]` để watchdog không coi worker mới tạo là stale trước lần cập nhật đầu tiên.

Các chỉ số được định nghĩa bằng:

- `BTN_THREAD_INDEX`
- `WIFI_MANAGER_INDEX`
- `LED_THREAD_INDEX`
- `DISPLAY_THREAD_INDEX`
- `WEBSERVER_THREAD_INDEX`

Main chỉ kiểm tra worker đã tạo thành công. Nếu `display_enabled = false` thì bỏ qua `DISPLAY_THREAD_INDEX`.

Mỗi worker cập nhật timestamp của chính nó dưới `state_mutex` khi hoàn thành một bước tiến triển thực sự.

Ví dụ:

| Worker | Thời điểm cập nhật heartbeat |
|---|---|
| `btn_thread` | Sau khi xử lý event hoặc hoàn thành một chu kỳ poll |
| `wifi_manager_thread` | Sau bootstrap, sau mỗi bước chuyển Wi-Fi và sau mỗi lần timed wait |
| `led_thread` | Sau khi kiểm tra trạng thái và hoàn thành chu kỳ điều khiển LED |
| `display_thread` | Sau khi hoàn thành snapshot/render hoặc chu kỳ heartbeat khi display_fault |
| `webserver_thread` | Sau khi hoàn thành request hoặc chu kỳ poll socket |

**Cơ chế giám sát:**

- Main kiểm tra watchdog mỗi 5 giây.
- Ngưỡng stale mặc định: 30 giây.
- Các worker có vòng lặp I/O cập nhật heartbeat theo chu kỳ poll/timer.
- Wi-Fi manager cập nhật heartbeat sau mỗi lần timed wait 5 giây.
- Các thao tác Wi-Fi, socket và driver phải có timeout để worker có cơ hội quay lại kiểm tra `running`.
- Không coi một worker đang thực hiện thao tác có deadline hợp lệ là bị treo nếu heartbeat vẫn được cập nhật theo các mốc tiến triển đã định nghĩa.

Nếu worker không tiến triển vượt ngưỡng:

1. Ghi log `LOG_ERR` qua syslog.
2. Đánh dấu `fatal_worker_stall = true`.
3. Yêu cầu shutdown hợp tác.
4. Main đặt `running = false` và broadcast `state_cond`.
5. Join các worker đã tạo.
6. Thoát với mã lỗi khác 0 để systemd restart service theo cấu hình.

Watchdog không sử dụng `pthread_cancel()` để cưỡng bức kết thúc worker vì worker có thể đang giữ mutex hoặc đang sử dụng FD.

**Signal handling:**

Signal handler của SIGTERM/SIGINT chỉ thực hiện:

```c
volatile sig_atomic_t stop_requested = 1;
```

---

## 8. Edge Case / Failure Handling dự kiến

| Tình huống | Cách xử lý dự kiến |
|---|---|
| Sai password Wi-Fi khi Smart Config | Station timeout 20 giây, cleanup và fallback Soft AP |
| Mất điện giữa lúc đang ghi file cấu hình Wi-Fi | Ghi file tạm, `fsync()` file, `rename()` nguyên tử và `fsync()` thư mục cha; kiểm tra CRC32 lúc boot |
| Webserver nhận request không hợp lệ | Validate METHOD/PATH/body; trả 400, 404 hoặc 413 phù hợp |
| Nhấn giữ nút trong lúc relay đang bật | Chỉ gửi yêu cầu chuyển Soft AP; không thay đổi trạng thái relay. Relay giữ trạng thái hiện tại cho đến khi có lệnh điều khiển mới hoặc hệ thống shutdown |
| GPIO button bounce | Debounce 20ms, không phát sinh request giả |
| Nhấn nút dưới 5 giây | Không chuyển Soft AP |
| Nhấn giữ nút ≥5 giây | Đặt `softap_requested` và đánh thức Wi-Fi manager |
| hostapd không khởi động | Timeout 10 giây, cleanup và retry tối đa 2 lần |
| dnsmasq không khởi động | Cleanup service, retry có giới hạn |
| hostapd và wpa_supplicant xung đột | Wi-Fi manager dừng service cũ trước khi khởi động service mới |
| DHCP không cấp IP | Timeout 20 giây, fallback Soft AP |
| `ioctl()` relay trả `EINVAL` | Không update `relay_state[]`, log ID/state không hợp lệ và trả HTTP 400 |
| `ioctl()` relay trả `EIO` hoặc lỗi phần cứng | Không update `relay_state[]`, log lỗi driver/GPIO và trả HTTP 500 |
| Relay ID không hợp lệ | Driver trả `-EINVAL` |
| Hai request relay đồng thời | Serialize ioctl bằng `relay_fd_mutex` |
| Relay active-low | Cấu hình polarity theo phần cứng thực tế |
| SPI không tồn tại lúc boot | Retry 5 lần, sau đó fallback sang LED/UART |
| TFT không phản hồi | Ghi log, disable display và tiếp tục vận hành gateway |
| HTTP body vượt 4096 bytes | Trả HTTP 413 |
| HTTP request sai định dạng | Trả HTTP 400 |
| Endpoint không tồn tại | Trả HTTP 404 |
| Client gửi dữ liệu quá chậm | Timeout socket |
| Nhiều cấu hình Wi-Fi liên tiếp | Last request wins |
| File config sai magic/version/CRC | Không sử dụng cấu hình, backup file lỗi và vào Soft AP |
| SIGTERM khi đang chuyển Wi-Fi | Dừng tiến trình con, kết thúc worker, join rồi cleanup |
| Worker không tiến triển | Watchdog ghi log, shutdown có kiểm soát và để systemd restart |
| Bootstrap Station thành công | Cập nhật SSID/IP, `WIFI_CONNECTED` và `last_progress` dưới `state_mutex` |
| Station thất bại khi boot hoặc cấu hình mới | Đặt `WIFI_DISCONNECTED`, cleanup Station; chỉ đặt `WIFI_SOFT_AP` khi AP đã active |
| SPI hoặc GPIO DC/RESET lỗi khi bootstrap | Retry tối đa 5 lần; `display_enabled=false`, không cấp phát buffer/không tạo `display_thread`; tiếp tục bằng LED/UART |
| `ioctl()` relay trả `EINVAL` | Log relay ID/state không hợp lệ, không cập nhật state, trả HTTP 400 |
| `ioctl()` relay trả `EIO` | Log lỗi driver/GPIO, không cập nhật state, trả HTTP 500 |
| BLK không có GPIO điều khiển | Đặt `BLK_ENABLED=0`; backlight theo kết nối cố định của module, không cần GPIO12 |
| BLK nối GPIO12 | Đặt `BLK_ENABLED=1`; bật GPIO12 trong khởi tạo TFT và giữ sáng ở cả hai mode |

### 8.1. Shutdown sequence

Signal handler chỉ đặt:

```c
volatile sig_atomic_t stop_requested = 1;
```

Không gọi mutex, printf, close hoặc hàm không async-signal-safe trong signal handler.

**Main thread — Supervisor shutdown:**

Main thread là nơi duy nhất thực hiện trình tự shutdown. Signal handler không trực tiếp dừng worker hoặc giải phóng tài nguyên.

Main thực hiện:

1. Kiểm tra `stop_requested` hoặc `fatal_worker_stall`.
2. Khóa `state_mutex`.
3. Đặt `state.running = false`.
4. Xóa các request Wi-Fi chưa xử lý.
5. Xóa password trong `state.request_wifi` bằng `secure_zero()`.
6. Gọi `pthread_cond_broadcast(&state_cond)`.
7. Unlock `state_mutex`.
8. Chờ các worker kết thúc.
9. Join từng worker đã tạo thành công.
10. Giải phóng tài nguyên sau khi tất cả worker đã join.

**Pseudocode main thread:**

```c
int main(void)
{
    bool btn_created = false;
    bool wifi_created = false;
    bool led_created = false;
    bool display_created = false;
    bool web_created = false;

    /* Initialize signal handling, mutexes, condition variable,
       SystemState and all required resources. */

    /* Create workers and set each *_created flag only
       after pthread_create() succeeds. */

    while (!stop_requested && !fatal_worker_stall) {
        struct timespec next_check;

        clock_gettime(CLOCK_MONOTONIC, &next_check);
        next_check.tv_sec += 5;

        while (!stop_requested && !fatal_worker_stall) {
            int ret = clock_nanosleep(CLOCK_MONOTONIC,
                                      TIMER_ABSTIME,
                                      &next_check,
                                      NULL);

            if (ret == EINTR) {
                break;
            }

            if (ret != 0) {
                break;
            }

            break;
        }

        if (stop_requested || fatal_worker_stall) {
            break;
        }

        watchdog_check_workers();
    }

    pthread_mutex_lock(&state_mutex);

    state.running = false;
    state.wifi_config_pending = false;
    state.softap_requested = false;

    secure_zero(&state.request_wifi,
                sizeof(state.request_wifi));

    pthread_cond_broadcast(&state_cond);

    pthread_mutex_unlock(&state_mutex);

    if (btn_created) {
        pthread_join(btn_tid, NULL);
    }

    if (wifi_created) {
        pthread_join(wifi_tid, NULL);
    }

    if (led_created) {
        pthread_join(led_tid, NULL);
    }

    if (display_created) {
        pthread_join(display_tid, NULL);
    }

    if (web_created) {
        pthread_join(web_tid, NULL);
    }

    /* Release resources only after all workers have joined. */

    return fatal_worker_stall ? 1 : 0;
}
```

**Nguyên tắc:**

- Không đóng FD trước khi thread sử dụng nó kết thúc.
- Không giải phóng buffer khi display thread vẫn đang render.
- Không destroy mutex khi vẫn có thread đang sử dụng.
- Không dùng `pthread_cancel()` làm cơ chế shutdown chính.
- Ưu tiên shutdown hợp tác và I/O có timeout.

`spidev` là syscall đồng bộ; userspace không thể đảm bảo ngắt cưỡng bức mọi trường hợp syscall bị kẹt trong kernel. `TimeoutStopSec=15` của systemd là giới hạn bảo vệ bên ngoài nếu quá trình shutdown không hoàn thành.

---

## 9. Bảng đối chiếu Requirement Coverage

| Requirement ID | Mô tả ngắn | Đề cập ở mục | Ghi chú |
|---|---|---|---|
| P1-M1 | Driver nút nhấn, GPIO interrupt, giữ ≥5s | 2, 3, 4.1, 5.2 | GPIO17 IRQ hai cạnh; kernel delayed_work xác nhận giữ >=5s; spinlock bảo vệ trạng thái; debounce 20ms |
| P1-M2 | Driver LED 3 trạng thái | 2, 3, 4.2, 5.1 | OFF / ON / BLINK 500ms; timer/workqueue |
| P1-M3 | Driver 4 relay | 2, 3, 4.3, 6.5 | GPIO5/6/13/16; ioctl điều khiển độc lập; kiểm tra ID |
| P1-M4 | Chuyển đổi Soft AP ↔ Station | 1, 2, 5.1–5.5 | Wi-Fi manager quản lý hostapd, dnsmasq, wpa_supplicant; timeout và fallback |
| P1-M5 | Webserver (config Wi-Fi + điều khiển relay) | 1, 2, 6 | HTTP thô qua TCP socket; form Wi-Fi và 4 endpoint relay |
| P1-M6 | Lưu Wi-Fi, tự kết nối lại | 5.1, 5.3, 5.6, 8 | Atomic rename, fsync, magic, version, CRC32; tự kết nối khi boot |
| P1-M7 | Màn hình hiển thị đúng 2 trạng thái | 1, 2, 3, 4.4 | TFT ST7789 SPI0: Station hiển thị SSID/IP; Soft AP hiển thị SSID AP và địa chỉ cấu hình |
| P1-M8 | LED phản ánh đúng trạng thái realtime | 2, 4.2, 5.1 | Connecting: nháy; Connected: sáng; Disconnected/Soft AP: tắt |
| P1-M9 | systemd service | 1, 2, 8 | Tự khởi động, xử lý SIGTERM, join worker, cleanup và restart khi lỗi |

---

## 10. Rủi ro em thấy khó nhất trong project này

Rủi ro lớn nhất là chuyển đổi ổn định giữa Soft AP và Station, đặc biệt khi Wi-Fi sai mật khẩu hoặc DHCP không cấp được IP; cần kiểm soát timeout, dừng đúng các service và fallback về Soft AP. Phần driver GPIO interrupt và đồng bộ trạng thái giữa các thread cũng cần kiểm thử kỹ để tránh race condition. Với màn hình ST7789, cần kiểm tra đúng trình tự khởi tạo, SPI mode, tốc độ clock, định dạng RGB565 và timing của các chân DC/RESET để tránh màn hình trắng hoặc hiển thị sai màu.