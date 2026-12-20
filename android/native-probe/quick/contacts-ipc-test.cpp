// Link with contacts-ipc.cpp, not with the host SysV implementation.
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/mman.h>
#include <cassert>
#include <cerrno>
#include <thread>

int main() {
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
