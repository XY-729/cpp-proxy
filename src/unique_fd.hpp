#pragma once
#include <utility>

#include <unistd.h>

class UniqueFd
{
public:
    explicit UniqueFd(int fd = -1) noexcept
        : fd_(fd)
    {
    }

    ~UniqueFd() noexcept
    {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept
    : fd_(std::exchange(other.fd_, -1))//将other.fd_的值赋给fd_，然后将other.fd_设置为-1
    {
    }

    UniqueFd& operator=(UniqueFd&& other) noexcept
    {
        if (this != &other) {
            if (fd_ >= 0) {
                ::close(fd_);
            }

            fd_ = std::exchange(other.fd_, -1);
        }

        return *this;
    }
    int get() const noexcept
    {
        return fd_;
    }

private:
    int fd_;
};