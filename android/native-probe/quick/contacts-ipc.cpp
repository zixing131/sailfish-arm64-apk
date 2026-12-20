// Android has no SysV IPC. Only the single People process uses this private QtContacts transient store.
// shortcut: local to one process, replace with a shared service before enabling another contacts client.
#include <sys/mman.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <cerrno>
#include <climits>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <map>
#include <mutex>
#include <vector>

namespace {
struct Region { key_t key; void *data; size_t size; unsigned attached; };
struct Store {
    std::mutex mutex;
    std::condition_variable changed;
    std::map<int, std::vector<int>> semaphores;
    std::map<int, Region> regions;
    int nextRegion = 0;
};
Store &store() {
    static Store data;
    return data;
}
int fail(int code) { errno = code; return -1; }
}

extern "C" int semget(key_t key, int count, int flags) noexcept {
    if (key <= 0 || count < 0 || count > 3) return fail(EINVAL);
    auto &s = store();
    std::lock_guard<std::mutex> guard(s.mutex);
    auto it = s.semaphores.find(key);
    if (it != s.semaphores.end()) {
        if ((flags & IPC_CREAT) && (flags & IPC_EXCL)) return fail(EEXIST);
        return count <= int(it->second.size()) ? key : fail(EINVAL);
    }
    if (!(flags & IPC_CREAT)) return fail(ENOENT);
    if (!count) return fail(EINVAL);
    s.semaphores[key].resize(count);
    return key;
}

extern "C" int semctl(int id, int index, int command, ...) noexcept {
    auto &s = store();
    std::lock_guard<std::mutex> guard(s.mutex);
    auto it = s.semaphores.find(id);
    if (it == s.semaphores.end()) return fail(EINVAL);
    if (command == IPC_RMID) {
        s.semaphores.erase(it);
    } else {
        if (index < 0 || index >= int(it->second.size())) return fail(EINVAL);
        if (command == GETVAL) return it->second[index];
        if (command != SETVAL) return fail(ENOTSUP);
        union Argument { int value; semid_ds *buf; unsigned short *array; };
        va_list args;
        va_start(args, command);
        int value = va_arg(args, Argument).value;
        va_end(args);
        if (value < 0 || value > 32767) return fail(ERANGE);
        it->second[index] = value;
    }
    s.changed.notify_all();
    return 0;
}

extern "C" int semtimedop(int id, sembuf *ops, size_t count, const timespec *timeout) {
    if (!ops || count != 1 || (ops->sem_flg & ~(IPC_NOWAIT | SEM_UNDO))) return fail(ENOTSUP);
    if (timeout && (timeout->tv_sec < 0 || timeout->tv_sec > 86400 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000))
        return fail(EINVAL);
    auto &s = store();
    std::unique_lock<std::mutex> guard(s.mutex);
    auto ready = [&] {
        auto it = s.semaphores.find(id);
        if (it == s.semaphores.end() || ops->sem_num >= it->second.size()) return true;
        int value = it->second[ops->sem_num];
        return ops->sem_op == 0 ? value == 0 : value + ops->sem_op >= 0;
    };
    if (!ready()) {
        if (ops->sem_flg & IPC_NOWAIT) return fail(EAGAIN);
        if (!timeout) s.changed.wait(guard, ready);
        else if (!s.changed.wait_for(guard, std::chrono::seconds(timeout->tv_sec) + std::chrono::nanoseconds(timeout->tv_nsec), ready))
            return fail(EAGAIN);
    }
    auto it = s.semaphores.find(id);
    if (it == s.semaphores.end()) return fail(EIDRM);
    if (ops->sem_num >= it->second.size()) return fail(EFBIG);
    auto &value = it->second[ops->sem_num];
    if (value + ops->sem_op > 32767) return fail(ERANGE);
    // SEM_UNDO is process-scoped: process exit discards this entire transient namespace.
    value += ops->sem_op;
    s.changed.notify_all();
    return 0;
}

extern "C" int semop(int id, sembuf *ops, size_t count) {
    return semtimedop(id, ops, count, nullptr);
}

extern "C" int shmget(key_t key, size_t size, int flags) noexcept {
    if (key == IPC_PRIVATE || size > (64u << 20)) return fail(EINVAL);
    auto &s = store();
    std::lock_guard<std::mutex> guard(s.mutex);
    // Sailfish Qt generates signed keys. A region identifier, unlike a key, must be non-negative.
    for (const auto &item : s.regions) {
        if (item.second.key != key) continue;
        if ((flags & IPC_CREAT) && (flags & IPC_EXCL)) return fail(EEXIST);
        return size <= item.second.size ? item.first : fail(EINVAL);
    }
    if (!(flags & IPC_CREAT)) return fail(ENOENT);
    if (!size || s.nextRegion == INT_MAX) return fail(EINVAL);
    void *data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (data == MAP_FAILED) return -1;
    int id = ++s.nextRegion;
    s.regions.emplace(id, Region{key, data, size, 0});
    return id;
}

extern "C" void *shmat(int id, const void *address, int flags) noexcept {
    auto &s = store();
    std::lock_guard<std::mutex> guard(s.mutex);
    auto it = s.regions.find(id);
    if (it == s.regions.end() || address || flags) { errno = EINVAL; return MAP_FAILED; }
    ++it->second.attached;
    return it->second.data;
}

extern "C" int shmdt(const void *address) noexcept {
    auto &s = store();
    std::lock_guard<std::mutex> guard(s.mutex);
    for (auto &item : s.regions) {
        if (item.second.data == address && item.second.attached) {
            --item.second.attached;
            return 0;
        }
    }
    return fail(EINVAL);
}

extern "C" int shmctl(int id, int command, shmid_ds *info) noexcept {
    auto &s = store();
    std::lock_guard<std::mutex> guard(s.mutex);
    auto it = s.regions.find(id);
    if (it == s.regions.end()) return fail(EINVAL);
    if (command == IPC_STAT && info) {
        *info = {};
        info->shm_segsz = it->second.size;
        info->shm_nattch = it->second.attached;
        return 0;
    }
    if (command != IPC_RMID) return fail(ENOTSUP);
    if (it->second.attached) return fail(EBUSY);
    if (munmap(it->second.data, it->second.size)) return -1;
    s.regions.erase(it);
    return 0;
}
