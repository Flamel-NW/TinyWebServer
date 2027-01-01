#include "timer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace std::chrono;
using Clock = TimerUtil::Clock;
constexpr size_t promoted = 1024;

// 在同一批空闲连接前反复插入更早的期限。CTest 给整批操作留出宽松的
// 超时，避免以单次微秒级计时判定性能，同时能截获逐项扫描整个背景的退化。
void stress() {
    const auto now = Clock::now();
    std::vector<TimerUtil> idle(64000);
    TimerUtil active;
    TimerList timers;
    for (auto& node : idle) {
        node.expire = now + seconds(15);
        timers.add_timer(&node);
    }
    for (size_t i = 0; i < 512 * promoted; ++i) {
        active.expire = now + seconds(16);
        timers.add_timer(&active);
        active.expire = now + seconds(1);
        timers.modify_timer(&active);
        if (timers.pop_expired(active.expire) != &active || timers.wait_ms(now) != 15000)
            throw std::runtime_error("提前到期或复用后背景定时器异常");
    }
}

// 只计时提前调整。构造、校验以及清空背景定时器均放在计时区间外。
double run(size_t background) {
    const auto now = Clock::now();
    std::vector<TimerUtil> nodes(background + promoted);
    TimerList timers;
    for (size_t i = 0; i < nodes.size(); ++i) {
        nodes[i].expire = now + seconds(15) + microseconds(i);
        timers.add_timer(&nodes[i]);
    }

    const auto start = Clock::now();
    for (size_t i = 0; i < promoted; ++i) {
        auto& node = nodes[background + i];
        node.expire = now + seconds(1) + microseconds(i);
        timers.modify_timer(&node);
    }
    const auto elapsed = Clock::now() - start;

    if (timers.wait_ms(now) != 1000)
        throw std::runtime_error("提前后的最早期限错误");
    for (size_t i = 0; i < promoted; ++i) {
        if (timers.pop_expired(now + seconds(2)) != &nodes[background + i])
            throw std::runtime_error("提前到期的节点丢失或乱序");
    }
    if (timers.pop_expired(now + seconds(2)) || timers.wait_ms(now) != 15000)
        throw std::runtime_error("背景定时器过早到期");
    for (size_t i = 0; i < background; ++i) {
        if (timers.pop_expired(now + seconds(16)) != &nodes[i])
            throw std::runtime_error("背景定时器丢失或乱序");
    }
    if (timers.wait_ms(now) != -1)
        throw std::runtime_error("定时器未清空");
    return duration<double, std::milli>(elapsed).count();
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--stress") {
        stress();
        return 0;
    }
    if (argc != 1)
        return 1;
    for (size_t count : {16384, 64000}) {
        std::array<double, 5> samples{};
        for (auto& sample : samples)
            sample = run(count);
        std::sort(samples.begin(), samples.end());
        std::cout << "background=" << count << " promoted=" << promoted
                  << " median_ms=" << samples[samples.size() / 2] << '\n';
    }
}
