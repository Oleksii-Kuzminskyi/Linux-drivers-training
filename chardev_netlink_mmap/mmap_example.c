#include <stdio.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>

#define MAP_SIZE 4096

int main(int argc, char *argv[])
{
    if (argc < 2)
    {
        return 0;
    }
    const char *dev_name = argv[1];

    int fd = open(dev_name, O_RDWR);
    if (fd < 0) 
    {
        printf("could not open device..\n");
        return -1;
    }

    char *driver_memory = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    if (driver_memory == MAP_FAILED) {
        printf("could not perform map..\n");
        close(fd);
        return -1;
    }
    strcpy(driver_memory, "hello from user\n");


    /* cleanup */
    munmap(driver_memory, MAP_SIZE);
    close(fd);

    return 0;
}