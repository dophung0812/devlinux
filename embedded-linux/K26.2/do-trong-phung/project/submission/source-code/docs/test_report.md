# Test Report — IoT Gateway SmartHome

Fill in actual target-hardware results. Do not mark PASS before running tests
and saving command output, kernel logs and service logs.

| ID | Test | Expected result | Actual result | Status |
|---|---|---|---|---|
| T01 | Load button driver | `/dev/gw_btn` exists | | NOT RUN |
| T02 | Button debounce | One event per valid edge | | NOT RUN |
| T03 | Hold button >=5s | Soft AP request is issued | | NOT RUN |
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
