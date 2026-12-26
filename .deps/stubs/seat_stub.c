/* Minimal link/runtime stub for libseat, which is not installed here.
   The nested/headless Wayland backends used for development do not open a seat. */
struct libseat;
int libseat_open_seat(void *listener, void *userdata, struct libseat **seat) { (void)listener; (void)userdata; if (seat) *seat = 0; return -1; }
int libseat_close_seat(struct libseat *seat) { (void)seat; return 0; }
int libseat_disable_seat(struct libseat *seat) { (void)seat; return 0; }
int libseat_get_fd(struct libseat *seat) { (void)seat; return -1; }
int libseat_dispatch(struct libseat *seat, int timeout) { (void)seat; (void)timeout; return -1; }
int libseat_open_device(struct libseat *seat, const char *path, int *fd) { (void)seat; (void)path; if (fd) *fd = -1; return -1; }
int libseat_close_device(struct libseat *seat, int fd) { (void)seat; (void)fd; return 0; }
int libseat_switch_session(struct libseat *seat, int session) { (void)seat; (void)session; return -1; }
const char *libseat_seat_name(struct libseat *seat) { (void)seat; return 0; }
void libseat_set_log_handler(struct libseat *seat, void *handler) { (void)seat; (void)handler; }
void libseat_set_log_level(int level) { (void)level; }
