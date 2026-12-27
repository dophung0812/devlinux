CC ?= gcc
CFLAGS += -Wall -Wextra -O2 -I../include -pthread
LDLIBS += -pthread -lgpiod
APP = gateway_app
SRC = app/main.c app/app_common.c app/btn_thread.c app/wifi_manager.c app/wifi_config.c app/led_thread.c app/display_thread.c app/webserver.c
OBJ = $(SRC:.c=.o)
.PHONY: all clean
all: $(APP)
$(APP): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
clean:
	rm -f $(OBJ) $(APP)
