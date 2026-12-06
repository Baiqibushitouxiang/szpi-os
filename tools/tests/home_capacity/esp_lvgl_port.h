#pragma once
#ifdef HOME_PACKAGE_HOST
int lvgl_port_lock(unsigned timeout);
void lvgl_port_unlock(void);
#else
#define lvgl_port_lock(timeout) ((void)(timeout))
#define lvgl_port_unlock() ((void)0)
#endif
