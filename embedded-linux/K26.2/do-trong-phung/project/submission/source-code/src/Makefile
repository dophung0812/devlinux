CC ?= gcc
CFLAGS += -Wall -Wextra -O2 -I../include -pthread
LDLIBS += -pthread -lgpiod
APP = gateway_app
SRC = app/main.c app/app_common.c app/btn_thread.c app/wifi_manager.c app/wifi_config.c app/led_thread.c app/display_thread.c app/webserver.c
OBJ = $(SRC:.c=.o)
.PHONY: all clean test-http
all: $(APP)
$(APP): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
test-http:
	$(CC) $(CFLAGS) -o ../tests/test_webserver_parser ../tests/test_webserver_parser.c app/app_common.c -pthread
	../tests/test_webserver_parser
clean:
	rm -f $(OBJ) $(APP) ../tests/test_webserver_parser
