#ifndef RK_BD_WIFI_H
#define RK_BD_WIFI_H

#include <stdbool.h>

#define BD_WIFI_MAX_ROWS 32

typedef struct {
    char address[18];
    char ssid_hex[65];
    char name[128];
    const char *security; /* "WPA/WPA2", "Open", "Unsupported" */
} bd_wifi_entry;

void bd_wifi_init(const char *app_dir, void (*changed)(void));
void bd_wifi_auto_start(void);
void bd_wifi_start_and_scan(void);
void bd_wifi_signal_stop(void);
void bd_wifi_stop(void);
void bd_wifi_poll(void);
int bd_wifi_fd(void);

bool bd_wifi_running(void);
bool bd_wifi_busy(void);
bool bd_wifi_connected(void);
bool bd_wifi_take_dirty(void);
const char *bd_wifi_connected_bssid(void);
const char *bd_wifi_status(void);

int bd_wifi_count(void);
const bd_wifi_entry *bd_wifi_at(int i);
bool bd_wifi_is_saved(const bd_wifi_entry *e);

bool bd_wifi_scan(void);
bool bd_wifi_connect(int idx, const char *password); /* empty pw on saved => recall */
bool bd_wifi_disconnect(void);
bool bd_wifi_forget(int idx);

#endif
