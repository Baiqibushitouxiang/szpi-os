#include "szapp.h"
#include "szapp_dir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int running, launches;
static const char *expected;
void *xTaskGetHandle(const char *name) { return running && !strcmp(name,"script_task") ? &running : NULL; }
esp_err_t fw_script_run_package(const char *path, char *source, size_t size, const char *perm)
{
    if (!expected || strcmp(path, expected) || !source || !size || !*perm) return ESP_FAIL;
    ++launches;
    running = 1;
    free(source);
    return ESP_OK;
}

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s\n",__LINE__,#x); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc >= 3);
    const char *id = argv[2];
    szapp_info_t info;
    if (!strcmp(argv[1], "scan-scale")) {
        size_t count = 0;
        szapp_launcher_entry_t first[64];
        CHECK(szapp_list_installed(NULL, 0, &count) == ESP_OK && count == 100);
        CHECK(szapp_list_installed(first, 64, &count) == ESP_ERR_INVALID_SIZE && count == 100);
        for (unsigned i = 0; i < 100; ++i) {
            char name[16];
            snprintf(name, sizeof(name), "scale-%03u", i);
            szapp_info_t hinted;
            CHECK(szapp_status(name, &info) == ESP_OK);
            CHECK(szapp_dir_status(name, true, &hinted) == ESP_OK);
            CHECK(!strcmp(hinted.name, info.name) && !strcmp(hinted.perm, info.perm));
            CHECK(hinted.version == info.version && hinted.api == info.api);
            CHECK(hinted.linked == (i == 17) && hinted.directory == (i == 17));
            if (i < 64) CHECK(!strcmp(first[i].id, name) && !strcmp(first[i].name, info.name));
        }
        CHECK(szapp_dir_status("bad-conflict", true, &info) == ESP_ERR_INVALID_STATE);
        CHECK(szapp_dir_status("bad-size", true, &info) == ESP_ERR_INVALID_SIZE);
        CHECK(szapp_dir_status("bad-head", true, &info) == ESP_ERR_INVALID_RESPONSE);
        CHECK(szapp_dir_status("bad-type", true, &info) == ESP_ERR_INVALID_STATE);
        return 0;
    }
    if (!strcmp(argv[1], "list")) {
        size_t count = 0;
        szapp_launcher_entry_t first[2];
        const size_t expected_count = (size_t)strtoul(id, NULL, 10);
        CHECK(szapp_list_installed(NULL, 0, &count) == ESP_OK && count == expected_count);
        CHECK(szapp_list_installed(first, 2, &count) == ESP_ERR_INVALID_SIZE && count == expected_count);
        CHECK(!strcmp(first[0].id, "alpha") && !strcmp(first[1].id, "beta"));
        CHECK(first[0].name[0] && first[1].name[0]);
        return 0;
    }
    if (!strcmp(argv[1], "reject")) {
        CHECK(szapp_install(id) != ESP_OK);
        CHECK(!launches);
        return 0;
    }
    if (!strcmp(argv[1], "locked")) {
        CHECK(szapp_install(id) == ESP_ERR_INVALID_STATE);
        CHECK(szapp_remove(id) != ESP_OK);
        return 0;
    }
    if (!strcmp(argv[1], "remove")) {
        CHECK(szapp_remove(id) == ESP_OK);
        CHECK(szapp_status(id, &info) == ESP_ERR_NOT_FOUND);
        return 0;
    }
    CHECK(!strcmp(argv[1], "install"));
    CHECK(szapp_status(id,&info)==ESP_ERR_NOT_FOUND);
    CHECK(szapp_install(id)==ESP_OK);
    CHECK(szapp_install(id)==ESP_ERR_INVALID_STATE);
    CHECK(szapp_status(id,&info)==ESP_OK && !strcmp(info.id,id) && info.version==1 && info.api==1);
    CHECK(info.name[0] && info.perm[0]);
    char path[128];
    snprintf(path,sizeof(path),"./apps/%s/main.lua",id);
    expected=path;
    CHECK(szapp_launch(id)==ESP_OK && launches==1);
    CHECK(szapp_remove(id)==ESP_ERR_INVALID_STATE);
    return 0;
}
