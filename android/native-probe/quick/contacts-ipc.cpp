// Android has no SysV IPC. Keep the local QtContacts store unless a private session opts in.
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <string>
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
union Argument { int value; semid_ds *buf; unsigned short *array; };

namespace shared {
bool enabled() {
    const char *value = std::getenv("SFOS_CONTACTS_IPC");
    return value && !std::strcmp(value, "1");
}

// One private, zero-filled ledger per session. Never lock the SQLite database or its token files.
constexpr int clients = 32;
struct Counter {
    int initial, delta[clients];
    int value() const {
        int n = initial;
        for (int d : delta) n += d;
        return n;
    }
};
struct Set { int id; key_t key; int count; Counter counters[3]; };
struct Segment {
    int id;
    key_t key;
    size_t size;
    int refs[clients];
    int attached() const {
        int n = 0;
        for (int count : refs) n += count;
        return n;
    }
};
struct Ledger {
    int nextId, sequence, used[clients];
    Set sets[32];
    Segment segments[64];
    void wake() {
        __atomic_add_fetch(&sequence, 1, __ATOMIC_RELEASE);
        syscall(SYS_futex, &sequence, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
    }
};

struct Session {
    int dir = -1, fd = -1, slot = -1;
    pid_t pid = 0;
    Ledger *ledger = nullptr;
    std::map<const void *, Segment *> mappings;
};
Session &session() {
    static Session s;
    return s;
}

bool privateFile(int fd, off_t *size) {
    struct stat st{};
    if (fstat(fd, &st)) return false;
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0777) != 0600) {
        errno = EACCES;
        return false;
    }
    *size = st.st_size;
    return true;
}

// POSIX record locks belong to the process. Keep a single descriptor open; closing any
// descriptor for this inode would drop both the transaction lock and our lifetime lease.
struct Guard {
    std::lock_guard<std::mutex> local{store().mutex};
    Session &s = session();
    Ledger *db = nullptr;
    bool locked = false;

    int record(int cmd, short type, int byte) {
        struct flock lock{};
        lock.l_type = type;
        lock.l_whence = SEEK_SET;
        lock.l_start = byte;
        lock.l_len = 1;
        if (fcntl(s.fd, cmd, &lock) < 0) return -1;
        return lock.l_type == F_UNLCK ? 0 : 1;
    }

    Guard() {
        struct stat path{}, pinned{};
        if (lstat("ipc", &path)) return;
        if (!S_ISDIR(path.st_mode) || path.st_uid != geteuid() || (path.st_mode & 07777) != 0700) { errno = EACCES; return; }
        if (s.dir < 0) s.dir = open("ipc", O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (s.dir < 0 || fstat(s.dir, &pinned)) return;
        if (pinned.st_dev != path.st_dev || pinned.st_ino != path.st_ino) { errno = ESTALE; return; }
        if (s.fd < 0) s.fd = openat(s.dir, "contacts-v1", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (s.fd < 0 || record(F_SETLKW, F_WRLCK, 0) < 0) return;
        locked = true;
        if (!s.ledger) {
            off_t size;
            if (!privateFile(s.fd, &size)) return;
            if (size && size != off_t(sizeof(Ledger))) { errno = EINVAL; return; }
            if (!size) {
                int error = posix_fallocate(s.fd, 0, sizeof(Ledger));
                if (error) { errno = error; return; }
            }
            void *p = mmap(nullptr, sizeof(Ledger), PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0);
            if (p == MAP_FAILED) return;
            s.ledger = static_cast<Ledger *>(p);
        }
        if (s.pid != getpid()) {
            s.pid = getpid();
            s.slot = -1;
            s.mappings.clear(); // Data mappings use MADV_DONTFORK; children must attach independently.
        }
        int available = -1;
        for (int i = 0; i < clients; ++i) {
            if (i == s.slot) continue; // F_GETLK cannot see our own locks.
            if (s.ledger->used[i]) {
                int alive = record(F_GETLK, F_WRLCK, i + 1);
                if (alive < 0) return;
                if (alive) continue;
                // SEM_UNDO: discard the dead process's net changes, including connection increments.
                for (auto &set : s.ledger->sets)
                    for (auto &c : set.counters) c.delta[i] = 0;
                for (auto &region : s.ledger->segments) region.refs[i] = 0;
                s.ledger->used[i] = 0;
                s.ledger->wake();
            }
            available = i;
        }
        if (s.slot < 0) {
            if (available < 0) { errno = ENOSPC; return; }
            if (record(F_SETLK, F_WRLCK, available + 1) < 0) return;
            s.slot = available;
            s.ledger->used[s.slot] = 1;
        }
        db = s.ledger;
    }
    ~Guard() {
        int saved = errno;
        if (locked) record(F_SETLK, F_UNLCK, 0);
        errno = saved;
    }
};

std::string filename(int id) { return "region-" + std::to_string(id); }

int get(key_t key, size_t size, int flags, bool memory) {
    if (key == IPC_PRIVATE || (flags & ~(IPC_CREAT | IPC_EXCL | 0777))) return fail(ENOTSUP);
    if (size > (memory ? (64u << 20) : 3u)) return fail(EINVAL);
    Guard g;
    if (!g.db) return -1;
    auto find = [&](auto &entries, auto length) {
        int slot = -1;
        for (auto &entry : entries) {
            if (!entry.id) slot = int(&entry - entries);
            else if (entry.key == key) {
                if ((flags & IPC_CREAT) && (flags & IPC_EXCL)) return fail(EEXIST);
                return size <= size_t(length(entry)) ? entry.id : fail(EINVAL);
            }
        }
        if (!(flags & IPC_CREAT)) return fail(ENOENT);
        if (!size) return fail(EINVAL);
        if (slot < 0 || g.db->nextId == INT_MAX) return fail(ENOSPC);
        const int id = ++g.db->nextId;
        if (memory) {
            auto name = filename(id);
            int fd = openat(g.s.dir, name.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd < 0) return -1;
            int error = posix_fallocate(fd, 0, size);
            close(fd);
            if (error) {
                unlinkat(g.s.dir, name.c_str(), 0);
                return fail(error);
            }
        }
        auto &entry = entries[slot];
        entry = {};
        entry.key = key;
        length(entry) = size;
        entry.id = id;
        return id;
    };
    if (!memory) return find(g.db->sets, [](Set &s) -> int & { return s.count; });
    return find(g.db->segments, [](Segment &r) -> size_t & { return r.size; });
}

int control(int id, int index, int command, int value) {
    Guard g;
    if (!g.db) return -1;
    for (auto &set : g.db->sets) if (id > 0 && set.id == id) {
        if (command == IPC_RMID) set.id = 0;
        else {
            if (index < 0 || index >= 3 || index >= set.count) return fail(EINVAL);
            auto &c = set.counters[index];
            if (command == GETVAL) return c.value();
            if (command != SETVAL) return fail(ENOTSUP);
            if (value < 0 || value > 32767) return fail(ERANGE);
            c = {value, {}};
        }
        g.db->wake();
        return 0;
    }
    return fail(EINVAL);
}

int operate(int id, const sembuf &op, const timespec *timeout) {
    using namespace std::chrono;
    if (!(op.sem_flg & SEM_UNDO) || (op.sem_op != -1 && op.sem_op != 1)) return fail(ENOTSUP);
    auto deadline = timeout ? steady_clock::now() + seconds(timeout->tv_sec) + nanoseconds(timeout->tv_nsec)
                            : steady_clock::time_point::max();
    for (;;) {
        int *word, sequence;
        {
            Guard g;
            if (!g.db) return -1;
            Set *set = nullptr;
            for (auto &item : g.db->sets) if (id > 0 && item.id == id) set = &item;
            if (!set) return fail(EIDRM);
            if (op.sem_num >= 3 || op.sem_num >= set->count) return fail(EFBIG);
            auto &c = set->counters[op.sem_num];
            int value = c.value() + op.sem_op;
            if (value > 32767) return fail(ERANGE);
            if (value >= 0) {
                int &delta = c.delta[g.s.slot];
                // QtContacts only takes binary locks or increments its own connection count.
                // Reject transfers between processes whose undo could underflow or overflow.
                int bound = c.initial;
                for (int &d : c.delta) {
                    int n = d + (&d == &delta ? op.sem_op : 0);
                    if ((op.sem_op < 0 && n < 0) || (op.sem_op > 0 && n > 0)) bound += n;
                }
                if (bound < 0 || bound > 32767) return fail(ENOTSUP);
                delta += op.sem_op;
                g.db->wake();
                return 0;
            }
            if (op.sem_flg & IPC_NOWAIT) return fail(EAGAIN);
            word = &g.db->sequence;
            sequence = __atomic_load_n(word, __ATOMIC_ACQUIRE);
        }
        // Normal releases wake immediately. Kernel lease loss on process death needs a bounded recheck.
        auto remaining = duration_cast<nanoseconds>(deadline - steady_clock::now()).count();
        if (remaining <= 0) return fail(EAGAIN);
        timespec wait{0, remaining < 100000000 ? long(remaining) : 100000000L};
        if (syscall(SYS_futex, word, FUTEX_WAIT, sequence, &wait, nullptr, 0) < 0
                && errno != EAGAIN && errno != ETIMEDOUT) return -1;
        if (steady_clock::now() >= deadline) return fail(EAGAIN);
    }
}

Segment *segment(Guard &g, int id) {
    if (!g.db) return nullptr;
    for (auto &r : g.db->segments) if (id > 0 && r.id == id) return &r;
    errno = EINVAL;
    return nullptr;
}

void *attach(int id) {
    Guard g;
    auto *r = segment(g, id);
    if (!r) return MAP_FAILED;
    int fd = openat(g.s.dir, filename(id).c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return MAP_FAILED;
    off_t size;
    void *p = MAP_FAILED;
    if (privateFile(fd, &size)) {
        if (size != off_t(r->size)) errno = EINVAL;
        else p = mmap(nullptr, r->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    int error = errno;
    close(fd);
    if (p == MAP_FAILED) { errno = error; return MAP_FAILED; }
    if (madvise(p, r->size, MADV_DONTFORK)) {
        error = errno;
        munmap(p, r->size);
        errno = error;
        return MAP_FAILED;
    }
    g.s.mappings.emplace(p, r);
    ++r->refs[g.s.slot];
    return p;
}

int detach(const void *p) {
    Guard g;
    if (!g.db) return -1;
    auto it = g.s.mappings.find(p);
    if (it == g.s.mappings.end()) return fail(EINVAL);
    auto *r = it->second;
    if (munmap(const_cast<void *>(p), r->size)) return -1;
    --r->refs[g.s.slot];
    g.s.mappings.erase(it);
    return 0;
}

int regionControl(int id, int command, shmid_ds *info) {
    Guard g;
    auto *r = segment(g, id);
    if (!r) return -1;
    if (command == IPC_STAT && info) {
        *info = {};
        info->shm_segsz = r->size;
        info->shm_nattch = r->attached();
        return 0;
    }
    if (command != IPC_RMID) return fail(ENOTSUP);
    if (r->attached()) return fail(EBUSY);
    if (unlinkat(g.s.dir, filename(id).c_str(), 0)) return -1;
    r->id = 0;
    return 0;
}
} // namespace shared
}

extern "C" int semget(key_t key, int count, int flags) noexcept {
    if (shared::enabled()) return shared::get(key, count, flags, false);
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
    int value = 0;
    if (command == SETVAL) {
        va_list args;
        va_start(args, command);
        value = va_arg(args, Argument).value;
        va_end(args);
    }
    if (shared::enabled()) return shared::control(id, index, command, value);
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
    if (shared::enabled()) return shared::operate(id, *ops, timeout);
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
    if (shared::enabled()) return shared::get(key, size, flags, true);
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
    if (shared::enabled()) {
        if (address || flags) { errno = ENOTSUP; return MAP_FAILED; }
        return shared::attach(id);
    }
    auto &s = store();
    std::lock_guard<std::mutex> guard(s.mutex);
    auto it = s.regions.find(id);
    if (it == s.regions.end() || address || flags) { errno = EINVAL; return MAP_FAILED; }
    ++it->second.attached;
    return it->second.data;
}

extern "C" int shmdt(const void *address) noexcept {
    if (shared::enabled()) return shared::detach(address);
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
    if (shared::enabled()) return shared::regionControl(id, command, info);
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
