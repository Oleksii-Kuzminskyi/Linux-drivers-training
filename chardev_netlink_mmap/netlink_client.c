#include <sys/types.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <string.h>
#include <asm/types.h>
#include <linux/netlink.h>
#include <linux/socket.h>
#include <errno.h>

#define NETLINK_USER 17 /* same as kernel */
#define MAX_PAYLOAD  1024 


int main(int argc, char *argv[])
{
    int sock_fd = socket(PF_NETLINK, SOCK_RAW, NETLINK_USER);
    if (sock_fd < 0)
    {
        printf("could not create socket..\n");
        return -1;
    }

    struct sockaddr_nl src_addr;
    memset(&src_addr, 0, sizeof(src_addr));
    src_addr.nl_family = AF_NETLINK;
    src_addr.nl_pid = getpid(); /* self pid */

    if(bind(sock_fd, (struct sockaddr*)&src_addr, sizeof(src_addr)))
    {
        printf("could not bind socket..\n");
        close(sock_fd);
        return -1;
    }

    struct sockaddr_nl dest_addr;
    memset(&dest_addr, 0, sizeof(dest_addr));
    dest_addr.nl_family = AF_NETLINK;
    dest_addr.nl_pid = 0;       /* For Linux Kernel */
    dest_addr.nl_groups = 0;    /* unicast */


    /* nlh: contains "Hello" msg */
    struct nlmsghdr *nlh = (struct nlmsghdr *)malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh->nlmsg_len = NLMSG_SPACE(MAX_PAYLOAD);
    nlh->nlmsg_pid = getpid(); 
    nlh->nlmsg_flags = 0;


    /* nlh2: contains received msg */
    struct nlmsghdr *nlh2 = (struct nlmsghdr *)malloc(NLMSG_SPACE(MAX_PAYLOAD));
    memset(nlh2, 0, NLMSG_SPACE(MAX_PAYLOAD));
    nlh2->nlmsg_len = NLMSG_SPACE(MAX_PAYLOAD);
    nlh2->nlmsg_pid = getpid();
    nlh2->nlmsg_flags = 0; 

    strcpy(NLMSG_DATA(nlh), "Hello this is a msg from userspace");

    struct iovec iov;
    iov.iov_base = (void *)nlh;         
    iov.iov_len = nlh->nlmsg_len;

    struct msghdr msg;
    msg.msg_name = (void *)&dest_addr;  
    msg.msg_namelen = sizeof(dest_addr);
    msg.msg_iov = &iov;                 
    msg.msg_iovlen = 1;

    struct iovec iov2;
    iov2.iov_base = (void *)nlh2;
    iov2.iov_len = nlh2->nlmsg_len;

    struct msghdr resp;
    resp.msg_name = (void *)&dest_addr;
    resp.msg_namelen = sizeof(dest_addr);
    resp.msg_iov = &iov2;
    resp.msg_iovlen = 1;

    /* sending message to kernel */
    int ret = sendmsg(sock_fd, &msg, 0);   
    printf("send ret: %d\n", ret);

    recvmsg(sock_fd, &resp, 0);
    printf("Received message payload: %s\n", (char *) NLMSG_DATA(nlh2));

    close(sock_fd);

    return 0;
}