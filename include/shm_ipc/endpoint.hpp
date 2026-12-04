#ifndef SHM_IPC_ENDPOINT_HPP_
#define SHM_IPC_ENDPOINT_HPP_
#include "common.hpp"

namespace shm {
class Endpoint
{
 public:
    explicit Endpoint(std::string_view path) noexcept
    {
        address_.sun_family = AF_UNIX;
        valid_              = CopyUnixPath(UriToPath(path), address_.sun_path, sizeof(address_.sun_path));
    }
    bool Valid() const noexcept
    {
        return valid_;
    }
    const char* Path() const noexcept
    {
        return address_.sun_path;
    }
    const sockaddr_un& Address() const noexcept
    {
        return address_;
    }

 private:
    sockaddr_un address_{};
    bool valid_ = false;
};
}  // namespace shm
#endif
