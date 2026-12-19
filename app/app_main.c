#include "phos/log.h"

static const char* TAG = "APP_MAIN";

// Main function inside of super mario 64
extern void main_func();

int main() {
    phos_logi(TAG, "Welcome to SM64.");

    main_func();

    return 0;
}
