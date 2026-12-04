#ifndef PLAYERBOT_SELFBOT_PROGRESS_WATCH_H
#define PLAYERBOT_SELFBOT_PROGRESS_WATCH_H

#include <algorithm>
#include <cstdint>

namespace SelfbotAudit
{
    // Time between adjacent observations only. A gap (combat, casting, recovery or a suspended trip) adds no time.
    class ProgressWatch
    {
    public:
        enum class Event { None, Stalled, ProgressResumed };

        Event Observe(uint32_t now, bool progress, uint32_t limit, bool exhausted = false)
        {
            uint32_t const interval = now - _last;
            if (_started && interval <= 2500)
                _elapsed = std::min(limit, _elapsed + interval);
            _started = true;
            _last = now;

            if (progress)
            {
                bool const resumed = _reported;
                _reported = false;
                _elapsed = 0;
                if (resumed)
                    return Event::ProgressResumed;
            }
            if (!_reported && (exhausted || _elapsed >= limit))
            {
                _reported = true;
                return Event::Stalled;
            }
            return Event::None;
        }

        uint32_t Elapsed() const { return _elapsed; }

    private:
        bool _started = false;
        bool _reported = false;
        uint32_t _last = 0;
        uint32_t _elapsed = 0;
    };
}

#endif
