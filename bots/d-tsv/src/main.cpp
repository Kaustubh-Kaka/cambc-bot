// Dispatch draft and gameplay; a failed turn is logged and still yields.
#include <cambc.h>
#include <iostream>
#include "bot.hpp"
#include "draft.hpp"
#include "log.hpp"

int main() {
    Bot bot;
    while (true) {
        try {
            if (cambc::is_draft())
                play_draft();
            else
                bot.play_turn();
        } catch (const cambc::error& error) {
            tel::emit("error", "code", int(error.code()), "phase", tel::phase, "msg", error.what());
        } catch (const std::exception& error) {
            tel::emit("error", "msg", error.what());
        } catch (...) {
            tel::emit("error", "msg", "unknown");
        }
        cambc::end_turn();
    }
}
