// Link with contacts-ipc.cpp, not with the host SysV implementation.
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/mman.h>
#include <cassert>
#include <cerrno>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef NDEBUG
#error Run the IPC tests with assertions enabled
#endif

static void localChecks() {
    union Argument { int value; semid_ds *buf; unsigned short *array; } initial{1};
    assert(semget(1, 3, 0) == -1 && errno == ENOENT);
    int id = semget(1, 3, IPC_CREAT | IPC_EXCL | 0600);
    assert(id >= 0 && semget(1, 3, IPC_CREAT | IPC_EXCL) == -1 && errno == EEXIST);
    assert(semctl(id, 0, SETVAL, initial) == 0);
    sembuf take{0, -1, SEM_UNDO}, give{0, 1, SEM_UNDO};
    assert(!semop(id, &take, 1) && semctl(id, 0, GETVAL) == 0);
    timespec shortWait{0, 1000000};
    assert(semtimedop(id, &take, 1, &shortWait) == -1 && errno == EAGAIN);
    std::thread releaser([&] { assert(!semop(id, &give, 1)); });
    timespec wait{2, 0};
    assert(!semtimedop(id, &take, 1, &wait));
    releaser.join();
    assert(!semctl(id, 0, IPC_RMID));
    assert(shmget(2, 0, 0600) == -1 && errno == ENOENT);
    int region = shmget(2, 512, IPC_CREAT | IPC_EXCL | 0600);
    assert(region >= 0 && shmget(2, 0, 0600) == region);
    int other = shmget(-2, 512, IPC_CREAT | IPC_EXCL | 0600);
    assert(other >= 0 && other != region && shmget(-2, 0, 0600) == other);
    assert(!shmctl(other, IPC_RMID, nullptr));
    auto *a = static_cast<char *>(shmat(region, nullptr, 0));
    auto *b = static_cast<char *>(shmat(region, nullptr, 0));
    assert(a != MAP_FAILED && b != MAP_FAILED);
    a[511] = 42;
    shmid_ds info{};
    assert(b[511] == 42 && !shmctl(region, IPC_STAT, &info) && info.shm_nattch == 2 && info.shm_segsz == 512);
    assert(!shmdt(a) && shmctl(region, IPC_RMID, nullptr) == -1 && errno == EBUSY);
    assert(!shmdt(b) && !shmctl(region, IPC_RMID, nullptr));
    assert(shmat(region, nullptr, 0) == MAP_FAILED);
}

static int childStatus(pid_t pid) {
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    return status;
}

int main() {
    alarm(20);
    assert(!unsetenv("SFOS_CONTACTS_IPC"));
    localChecks();

    char dir[] = "/tmp/sfos-contacts-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    assert(!setenv("SFOS_CONTACTS_IPC", "1", 1));
    constexpr int create = IPC_CREAT | IPC_EXCL | 0600;
    assert(semget(1, 3, create) == -1 && errno == ENOENT);
    assert(!symlink(".", "ipc"));
    assert(shmget(-2, 512, create) == -1 && errno == EACCES);
    assert(!unlink("ipc") && !mkdir("ipc", 0700) && !chmod("ipc", 0755));
    assert(semget(1, 3, create) == -1 && errno == EACCES);
    assert(!chmod("ipc", 0700));

    // Independent first opens must elect exactly one creator.
    pid_t pid = fork();
    assert(pid >= 0);
    int id = semget(1, 3, create);
    bool won = id >= 0;
    assert(won || errno == EEXIST);
    if (!pid) _exit(won ? 1 : 0);
    int status = childStatus(pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == int(!won));
    id = semget(1, 3, 0);
    union Argument { int value; semid_ds *buf; unsigned short *array; } initial{1};
    assert(id > 0 && !semctl(id, 0, SETVAL, initial) && !semctl(id, 2, SETVAL, initial));
    int region = shmget(-2, 512, create);
    assert(region > 0 && shmget(-2, 512, create) == -1 && errno == EEXIST);
    assert(shmget(-2, 513, 0) == -1 && errno == EINVAL);
    auto *n = static_cast<int *>(shmat(region, nullptr, 0));
    assert(n != MAP_FAILED && !*n);
    sembuf take{2, -1, SEM_UNDO}, give{2, 1, SEM_UNDO}, join{1, 1, SEM_UNDO};
    int ready[2];
    assert(!pipe(ready));
    pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(10);
        close(ready[0]);
        assert(semget(1, 3, 0) == id && shmget(-2, 0, 0600) == region);
        auto *p = static_cast<int *>(shmat(region, nullptr, 0));
        assert(p != MAP_FAILED && !semop(id, &join, 1) && !semop(id, &take, 1));
        *p = 42;
        assert(write(ready[1], "!", 1) == 1);
        for (;;) pause();
    }
    close(ready[1]);
    char byte;
    assert(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    shmid_ds info{};
    assert(!shmctl(region, IPC_STAT, &info) && info.shm_nattch == 2 && info.shm_segsz == 512 && *n == 42);
    assert(shmctl(region, IPC_RMID, nullptr) == -1 && errno == EBUSY);
    assert(semctl(id, 1, GETVAL) == 1 && semctl(id, 2, GETVAL) == 0);
    int independent = semget(2, 1, create);
    sembuf otherLock{0, -1, SEM_UNDO | IPC_NOWAIT};
    assert(independent > 0 && !semctl(independent, 0, SETVAL, initial));
    assert(!semop(independent, &otherLock, 1) && !semctl(independent, 0, IPC_RMID));
    sembuf batch[] = {take, give};
    assert(semop(id, batch, 2) == -1 && errno == ENOTSUP);
    sembuf nowait{2, -1, SEM_UNDO | IPC_NOWAIT};
    assert(semop(id, &nowait, 1) == -1 && errno == EAGAIN);
    timespec timeout{0, 20000000};
    auto start = std::chrono::steady_clock::now();
    assert(semtimedop(id, &take, 1, &timeout) == -1 && errno == EAGAIN);
    assert(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(20));
    std::thread killer([pid] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        assert(!kill(pid, SIGKILL));
    });
    timespec recovery{2, 0};
    assert(!semtimedop(id, &take, 1, &recovery));
    killer.join();
    assert(!semop(id, &give, 1));
    status = childStatus(pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(semctl(id, 1, GETVAL) == 0 && semctl(id, 2, GETVAL) == 1);
    assert(!shmctl(region, IPC_STAT, &info) && info.shm_nattch == 1);

    // Separate opens: the semaphore must serialize a file update as well as the shared mapping.
    int fd = open("counter", O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && write(fd, n, sizeof(int)) == sizeof(int) && !close(fd));
    pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(10);
        n = static_cast<int *>(shmat(region, nullptr, 0));
    }
    fd = open("counter", O_RDWR);
    assert(n != MAP_FAILED && fd >= 0);
    for (int i = 0; i < 500; ++i) {
        assert(!semop(id, &take, 1));
        int old;
        assert(pread(fd, &old, sizeof(old), 0) == sizeof(old) && old == *n);
        std::this_thread::yield();
        *n = old + 1;
        assert(pwrite(fd, n, sizeof(int), 0) == sizeof(int));
        assert(!semop(id, &give, 1));
    }
    assert(!close(fd));
    if (!pid) { assert(!shmdt(n)); _exit(0); }
    assert(childStatus(pid) == 0 && *n == 1042 && !unlink("counter"));
    assert(!shmdt(n) && !shmctl(region, IPC_RMID, nullptr));
    int fresh = shmget(-2, 512, create);
    assert(fresh > 0 && fresh != region && shmat(region, nullptr, 0) == MAP_FAILED);
    n = static_cast<int *>(shmat(fresh, nullptr, 0));
    assert(n != MAP_FAILED && !*n && !shmdt(n));
    assert(!shmctl(fresh, IPC_RMID, nullptr) && !semctl(id, 0, IPC_RMID));
    assert(!unlink("ipc/contacts-v1") && !rmdir("ipc") && !chdir("/") && !rmdir(dir));
}
