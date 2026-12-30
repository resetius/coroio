#include "select.hpp"

namespace NNet {

#ifdef _WIN32
    TSelect::TSelect()
        : DummySocket_(*this, PF_INET)
    {
        FD_ZERO(&ReadFds_);
        FD_ZERO(&WriteFds_);

        MaxFd_ = std::max<int>(MaxFd_, DummySocket_.Fd());
    }
#endif

void TSelect::Poll() {
#ifdef _WIN32
    FD_SET(DummySocket_.Fd(), ReadFds());
#endif

    auto ts = GetTimeout();

    if (static_cast<int>(InEvents_.size()) <= MaxFd_) {
        InEvents_.resize(MaxFd_+1);
    }

#ifndef _WIN32
    constexpr int bits = sizeof(fd_mask)*8;

    if (MaxFd_ >= static_cast<int>(ReadFds_.size())*bits) {
        ReadFds_.resize((MaxFd_+bits)/bits);
        WriteFds_.resize((MaxFd_+bits)/bits);
    }
#endif

    for (auto& pending : Changes_) {
        int fd = pending.Fd;
        auto& ev = InEvents_[fd];
        const auto ch = Resolve(pending, ev);
        if (!ch.Type) {
            continue;
        }
        if (ch.Handle) {
            if (ch.Type & TEvent::READ) {
                FD_SET(fd, ReadFds()); ev.Read = ch.Handle;
            }
            if (ch.Type & TEvent::WRITE) {
                FD_SET(fd, WriteFds()); ev.Write = ch.Handle;
            }
        } else {
            if (ch.Type & TEvent::READ) {
                FD_CLR(fd, ReadFds()); ev.Read = {};
            }
            if (ch.Type & TEvent::WRITE) {
                FD_CLR(fd, WriteFds()); ev.Write = {};
            }
        }
        if (ch.Type & TEvent::CLOSE) {
            CloseDescriptor(pending);
        }
    }

    Reset();

#ifdef _WIN32
    timeval tv;
    tv.tv_sec = ts.tv_sec;
    tv.tv_usec = ts.tv_nsec / 1000;
    fd_set exceptFds = WriteFds_;
    if (select(InEvents_.size(), ReadFds(), WriteFds(), &exceptFds, &tv) < 0) {
#else
    if (pselect(InEvents_.size(), ReadFds(), WriteFds(), nullptr, &ts, nullptr) < 0) {
#endif
        if (errno == EINTR) {
            return;
        }
        throw std::system_error(errno, std::generic_category(), "select");
    }

#ifdef _WIN32
    // Windows reports a failed connect in exceptfds, not in writefds.
    for (u_int i = 0; i < exceptFds.fd_count; ++i) {
        FD_SET(exceptFds.fd_array[i], WriteFds());
    }
#endif

    for (int k=0; k < static_cast<int>(InEvents_.size()); ++k) {
        auto ev = InEvents_[k];

        if (FD_ISSET(k, WriteFds())) {
            assert(ev.Write);
            ReadyEvents_.emplace_back(TEvent{k, TEvent::WRITE, ev.Write});
        } else if (ev.Write) {
            // fd was cleared by select, set it
            FD_SET(k, WriteFds());
        }
        if (FD_ISSET(k, ReadFds())) {
            assert(ev.Read);
            ReadyEvents_.emplace_back(TEvent{k, TEvent::READ, ev.Read});
        } else if (ev.Read) {
            // fd was cleared by select, set it
            FD_SET(k, ReadFds());
        }
    }

    ProcessTimers();
}

} // namespace NNet
