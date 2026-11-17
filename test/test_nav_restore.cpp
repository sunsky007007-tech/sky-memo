// Regression: deep-sleep navigation restore must accept Page::Ask.
//
// Page enum order is Home..Item..Ask. An upper bound of Page::Item rejected Ask
// and cleared nav on wake, so the panel still showed the answer while software
// returned to Home.
#include <cstdio>
#include <cstdint>

static int failures = 0;

#define CHECK(cond, label)                                \
    do {                                                  \
        bool ok_ = (cond);                                \
        if (!ok_) failures++;                             \
        printf("%-58s %s\n", label, ok_ ? "ok" : "FAIL"); \
    } while (0)

enum class Page : uint8_t { Home, Menu, List, Record, Settings, Sync, Item, Ask };

static bool restoreOk(uint8_t page, uint8_t maxPage) {
    return page <= maxPage;
}

int main() {
    printf("-- nav restore bounds --\n");
    CHECK((uint8_t)Page::Ask > (uint8_t)Page::Item, "Ask sorts after Item in the enum");

    // Buggy bound (historical).
    CHECK(!restoreOk((uint8_t)Page::Ask, (uint8_t)Page::Item),
          "bound=Item rejects Ask (the old bug)");

    // Fixed bound.
    CHECK(restoreOk((uint8_t)Page::Ask, (uint8_t)Page::Ask), "bound=Ask accepts Ask");
    CHECK(restoreOk((uint8_t)Page::Home, (uint8_t)Page::Ask), "bound=Ask accepts Home");
    CHECK(restoreOk((uint8_t)Page::Item, (uint8_t)Page::Ask), "bound=Ask accepts Item");
    CHECK(!restoreOk((uint8_t)Page::Ask + 1, (uint8_t)Page::Ask),
          "bound=Ask still rejects garbage past Ask");

    if (failures) {
        printf("\n%d failure(s)\n", failures);
        return 1;
    }
    printf("\nall ok\n");
    return 0;
}
