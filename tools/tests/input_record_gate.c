/* A known device whose node is examined as it goes away stays what it was
   (#230): the open succeeds, every probe fails, and nothing was learned. */
#define main blit_input_record_server_entry
#include "../../src/blit_server.c"
#undef main
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "INPUT_RECORD_FAIL line=%d %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    BlitRuntime *runtime = (BlitRuntime *)calloc(1, sizeof(*runtime));
    BlitOpenedDevice opened;
    BlitInputDevice *device, *again;
    unsigned long long revision;
    int discovered = 0;

    CHECK(runtime != NULL);
    memset(&opened, 0, sizeof(opened));
    opened.opened = 1;
    opened.fd[0] = opened.fd[1] = opened.fd[2] = -1;
    snprintf(opened.path, sizeof(opened.path), "/nonexistent/event0");
    snprintf(opened.name, sizeof(opened.name), "A keyboard");
    opened.kinds = BLIT_INPUT_KIND_KEYBOARD;
    opened.capabilities = BLIT_INPUT_CAP_KEYS;
    device = record_opened_device(runtime, &opened, &discovered);
    CHECK(device != NULL && discovered == 1 && device->kinds == BLIT_INPUT_KIND_KEYBOARD);
    revision = device->revision;

    opened.kinds = opened.capabilities = 0;
    opened.name[0] = '\0';
    again = record_opened_device(runtime, &opened, &discovered);
    CHECK(again == device && discovered == 0);
    CHECK(device->kinds == BLIT_INPUT_KIND_KEYBOARD && device->capabilities == BLIT_INPUT_CAP_KEYS);
    CHECK(device->revision == revision);

    /* A probe that did learn something is believed. */
    opened.kinds = BLIT_INPUT_KIND_POINTER;
    opened.capabilities = BLIT_INPUT_CAP_REL_X;
    record_opened_device(runtime, &opened, &discovered);
    CHECK(device->kinds == BLIT_INPUT_KIND_POINTER && device->revision == revision + 1);

    /* A new node that says nothing is of no kind. */
    snprintf(opened.path, sizeof(opened.path), "/nonexistent/event1");
    opened.kinds = opened.capabilities = 0;
    again = record_opened_device(runtime, &opened, &discovered);
    CHECK(again != NULL && again != device && discovered == 1 && again->kinds == 0);
    puts("INPUT_RECORD_PASS learned_nothing=kept contradicted=taken new_unknown=other");
    return 0;
}
