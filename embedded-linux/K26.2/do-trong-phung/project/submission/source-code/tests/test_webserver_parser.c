#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "../src/app/webserver.c"

static void run_case(const char *request, int expected_code, int expect_pending)
{
    int sv[2];
    char response[8192] = {0};
    size_t used = 0;
    ssize_t n;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(write(sv[1], request, strlen(request)) == (ssize_t)strlen(request));
    shutdown(sv[1], SHUT_WR);
    serve_client(sv[0]);
    n = read(sv[1], response, sizeof(response) - 1);
    if (n > 0)
        used = (size_t)n;
    response[used] = '\0';
    assert(strstr(response, expected_code == 200 ? " 200 " :
                           expected_code == 202 ? " 202 " :
                           expected_code == 400 ? " 400 " :
                           expected_code == 413 ? " 413 " :
                           expected_code == 409 ? " 409 " : " 500 ") != NULL);
    assert((int)g_state.wifi_config_pending == expect_pending);
    close(sv[0]);
    close(sv[1]);
}

static void test_html_escape(void)
{
    int sv[2];
    char response[8192] = {0};
    ssize_t n;
    const char request[] = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    g_state.wifi_state = WIFI_CONNECTED;
    snprintf(g_state.ssid, sizeof(g_state.ssid), "<script>alert(1)</script>");
    snprintf(g_state.ip, sizeof(g_state.ip), "192.0.2.10");
    assert(write(sv[1], request, sizeof(request) - 1) == (ssize_t)(sizeof(request) - 1));
    shutdown(sv[1], SHUT_WR);
    serve_client(sv[0]);
    n = read(sv[1], response, sizeof(response) - 1);
    assert(n > 0);
    response[n] = '\0';
    assert(strstr(response, " 200 OK\r\n") != NULL);
    assert(strstr(response, "&lt;script&gt;") != NULL);
    assert(strstr(response, "<script>") == NULL);
    close(sv[0]);
    close(sv[1]);
}

static void test_send_after_disconnect(void)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    close(sv[1]);
    assert(send_all(sv[0], "response", 8) < 0);
    close(sv[0]);
}

int main(void)
{
    const char *valid =
        "POST /wifi-config HTTP/1.1\r\nHost: localhost\r\n"
        "Content-Type: application/x-www-form-urlencoded\r\n"
        "Content-Length: 33\r\nConnection: close\r\n\r\n"
        "ssid=Home%20Net&password=12345678";
    const char *bad_escape =
        "POST /wifi-config HTTP/1.1\r\nHost: localhost\r\n"
        "Content-Length: 30\r\n\r\nssid=Home%GG&password=12345678";
    const char *duplicate_length =
        "POST /wifi-config HTTP/1.1\r\nHost: localhost\r\n"
        "Content-Length: 1\r\nContent-Length: 1\r\n\r\nx";
    const char *oversize =
        "POST /wifi-config HTTP/1.1\r\nHost: localhost\r\n"
        "Content-Length: 4097\r\n\r\n";
    const char *transfer_encoding =
        "POST /wifi-config HTTP/1.1\r\nHost: localhost\r\n"
        "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n";

    assert(pthread_cond_init(&g_state_cond, NULL) == 0);
    g_state.running = true;
    g_state.wifi_state = WIFI_SOFT_AP;
    g_state.wifi_config_pending = false;
    run_case(valid, 202, 1);
    g_state.wifi_config_pending = false;
    secure_zero(&g_state.request_wifi, sizeof(g_state.request_wifi));
    g_state.wifi_state = WIFI_CONNECTED;
    run_case(valid, 409, 0);
    g_state.wifi_state = WIFI_SOFT_AP;
    run_case(bad_escape, 400, 0);
    run_case(duplicate_length, 400, 0);
    run_case(oversize, 413, 0);
    run_case(transfer_encoding, 400, 0);
    test_html_escape();
    test_send_after_disconnect();
    pthread_cond_destroy(&g_state_cond);
    puts("HTTP parser edge-case tests: PASS");
    return 0;
}
