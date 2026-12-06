// Tests for MouseSpeedScaler: the relative-motion scale applied before deltas
// reach the host, including the remainder carried between events.

#include "streaming/input/mousespeedscaler.h"

#include <QTextStream>

#include <cmath>
#include <cstdio>

namespace {

bool check(bool value, const char* name, QTextStream& err)
{
    if (!value) {
        err << "FAIL: " << name << '\n';
        err.flush();
    }
    return value;
}

} // namespace

int main(int argc, char** argv)
{
    QTextStream out(stdout);
    QTextStream err(stderr);
    bool ok = true;

    {
        MouseSpeedScaler scaler;
        std::int32_t x = 0, y = 0;
        scaler.apply(5, -3, x, y);
        ok &= check(x == 5 && y == -3, "100% passes deltas through untouched", err);
    }

    {
        MouseSpeedScaler scaler;
        scaler.setScale(2.0f);
        std::int32_t x = 0, y = 0;
        scaler.apply(5, -3, x, y);
        ok &= check(x == 10 && y == -6, "200% doubles the deltas", err);
    }

    {
        // 25% of one pixel is 0.25: truncation alone would freeze the pointer,
        // so four single-pixel events have to add up to one.
        MouseSpeedScaler scaler;
        scaler.setScale(0.25f);
        std::int32_t x = 0, y = 0;
        std::int32_t total = 0;
        for (int i = 0; i < 8; ++i) {
            scaler.apply(1, 0, x, y);
            total += x;
        }
        ok &= check(total == 2, "small deltas accumulate instead of vanishing", err);

        // The remainder stays in (-1, 1): no drift beyond the input's own total.
        ok &= check(std::fabs(scaler.residualX) < 1.0f && std::fabs(scaler.residualY) < 1.0f,
                    "remainder is bounded", err);
    }

    {
        MouseSpeedScaler scaler;
        scaler.setScale(100.0f);
        ok &= check(scaler.scale == MouseSpeedScaler::MAX_SCALE, "scale clamps at the top", err);
        scaler.setScale(0.0f);
        ok &= check(scaler.scale == MouseSpeedScaler::MIN_SCALE, "scale clamps at the bottom", err);
        scaler.setScale(-5.0f);
        ok &= check(scaler.scale == MouseSpeedScaler::MIN_SCALE, "negative scale clamps", err);
        scaler.setScale(std::nanf(""));
        ok &= check(scaler.scale == 1.0f, "NaN falls back to 100%", err);
    }

    {
        // A zero-length event must not disturb the carry.
        MouseSpeedScaler scaler;
        scaler.setScale(0.5f);
        std::int32_t x = 0, y = 0;
        scaler.apply(1, 0, x, y); // 0.5 sent as nothing, 0.5 carried
        scaler.apply(0, 0, x, y); // must leave the carry alone
        scaler.apply(1, 0, x, y); // 0.5 + 0.5 = 1.0 -> one pixel, nothing carried
        ok &= check(x == 1, "a zero event does not consume the remainder", err);
    }

    if (!ok) {
        return 1;
    }
    out << "mouse_speed_scale=passed\n";
    return 0;
}
