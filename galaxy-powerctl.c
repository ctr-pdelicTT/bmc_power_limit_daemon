#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#define SOCKET_PATH "/run/galaxy-power/control.sock"
int main(int argc,char **argv) {
    char req[128];
    if(argc==2 && strcmp(argv[1],"get")==0) snprintf(req,sizeof(req),"GET\n");
    else if(argc==3 && strcmp(argv[1],"set")==0) {
        if(strlen(argv[2])>64) { fprintf(stderr,"Invalid limit\n"); return 2; }
        snprintf(req,sizeof(req),"SET %s\n",argv[2]);
    } else { fprintf(stderr,"Usage: %s get | set TOTAL_LIMIT_W\n",argv[0]); return 2; }
    int fd=socket(AF_UNIX,SOCK_STREAM,0);
    if(fd<0) { perror("socket"); return 1; }
    struct timeval tv={.tv_sec=2,.tv_usec=0};
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
    struct sockaddr_un addr={0}; addr.sun_family=AF_UNIX;
    snprintf(addr.sun_path,sizeof(addr.sun_path),"%s",SOCKET_PATH);
    if(connect(fd,(struct sockaddr *)&addr,sizeof(addr))<0) { perror("connect"); close(fd); return 1; }
    size_t len=strlen(req);
    if(write(fd,req,len)!=(ssize_t)len) { perror("write"); close(fd); return 1; }
    char reply[256]; ssize_t n=read(fd,reply,sizeof(reply)-1);
    if(n<=0) { perror("read"); close(fd); return 1; }
    reply[n]='\0'; fputs(reply,stdout); close(fd);
    return strncmp(reply,"OK ",3)==0?0:1;
}
