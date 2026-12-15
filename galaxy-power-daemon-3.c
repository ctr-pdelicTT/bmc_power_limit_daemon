#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <poll.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#define NUM_PSU 4
#define NUM_UBB 4
#define ASIC_PER_UBB 8
#define NUM_ASIC 32
#define PSU_ADDR 0x40
#define READ_POUT 0x97
#define ASIC_BASE_ADDR 0x58
#define ASIC_CMD 0x2B
#define PERIOD_NS 100000000L
#define SOCKET_PATH "/run/galaxy-power/control.sock"
#define STATE_DIR "/var/lib/galaxy-power"
#define STATE_PATH STATE_DIR "/limit.conf"

static const int psu_buses[NUM_PSU] = {24,25,26,27};
static const int ubb_buses[NUM_UBB] = {6,7,8,9};
static int psu_fd[NUM_PSU] = {-1,-1,-1,-1};
static int ubb_fd[NUM_UBB] = {-1,-1,-1,-1};
static volatile sig_atomic_t running = 1;
static int listen_fd = -1;
static int socket_owned = 0;
static uint32_t total_limit;

static void signal_handler(int sig) { (void)sig; running = 0; }
static double elapsed_ms(struct timespec a, struct timespec b) {
    return (b.tv_sec-a.tv_sec)*1000.0+(b.tv_nsec-a.tv_nsec)/1000000.0;
}
static double linear11(uint16_t raw) {
    int m=raw&0x7ff, n=(raw>>11)&0x1f;
    if(m&0x400) m-=0x800;
    if(n&0x10) n-=0x20;
    double power=m;
    if(n>=0) power*=(double)(1U<<n);
    else power/=(double)(1U<<-n);
    return power;
}
static void close_all(void) {
    for(int i=0;i<NUM_PSU;i++) if(psu_fd[i]>=0) close(psu_fd[i]);
    for(int i=0;i<NUM_UBB;i++) if(ubb_fd[i]>=0) close(ubb_fd[i]);
    if(listen_fd>=0) close(listen_fd);
    if(socket_owned) unlink(SOCKET_PATH);
}
static int open_devices(void) {
    for(int i=0;i<NUM_PSU;i++) {
        char path[64]; snprintf(path,sizeof(path),"/dev/i2c-%d",psu_buses[i]);
        psu_fd[i]=open(path,O_RDWR);
        if(psu_fd[i]<0) { perror(path); return -1; }
        if(ioctl(psu_fd[i],I2C_SLAVE,PSU_ADDR)<0) { perror("PSU I2C_SLAVE"); return -1; }
        printf("[GALAXY] PSU%d bus=%d addr=0x%02X\n",i+1,psu_buses[i],PSU_ADDR);
    }
    for(int i=0;i<NUM_UBB;i++) {
        char path[64]; snprintf(path,sizeof(path),"/dev/i2c-%d",ubb_buses[i]);
        ubb_fd[i]=open(path,O_RDWR);
        if(ubb_fd[i]<0) { perror(path); return -1; }
        printf("[GALAXY] UBB%d bus=%d opened\n",i+1,ubb_buses[i]);
    }
    return 0;
}
static int read_psu(int index,double *power) {
    union i2c_smbus_data data={0};
    struct i2c_smbus_ioctl_data args={.read_write=I2C_SMBUS_READ,.command=READ_PIN,
                                      .size=I2C_SMBUS_WORD_DATA,.data=&data};
    if(ioctl(psu_fd[index],I2C_SMBUS,&args)<0) return -1;
    *power=linear11(data.word); return 0;
}
static int i2c_write(int fd,uint8_t addr,uint8_t *buf,uint16_t len) {
    struct i2c_msg msg={.addr=addr,.flags=0,.len=len,.buf=buf};
    struct i2c_rdwr_ioctl_data data={.msgs=&msg,.nmsgs=1};
    int rc=ioctl(fd,I2C_RDWR,&data);
    if(rc!=1) { if(rc>=0) errno=EIO; return -1; }
    return 0;
}
static int send_power(int fd,uint8_t addr,uint32_t value) {
    uint8_t cmd51[6]={0x51,0x04,(uint8_t)value,(uint8_t)(value>>8),
                      (uint8_t)(value>>16),(uint8_t)(value>>24)};
    uint8_t cmd52[6]={0x52,0x04,ASIC_CMD,0x04,0x00,0x00};
    if(i2c_write(fd,addr,cmd51,sizeof(cmd51))<0) return -1;
    if(i2c_write(fd,addr,cmd52,sizeof(cmd52))<0) return -2;
    /* Readback deliberately disabled, as in the verified v2b version. */
    return 0;
}
static int parse_limit(const char *s,uint32_t *out) {
    if(!s||!*s||*s=='-') return -1;
    errno=0; char *end=NULL; unsigned long value=strtoul(s,&end,10);
    if(errno||*end||value==0||value>UINT32_MAX||value/NUM_ASIC>UINT16_MAX) return -1;
    *out=(uint32_t)value; return 0;
}
static int save_limit(uint32_t value) {
    if(mkdir(STATE_DIR,0700)<0 && errno!=EEXIST) return -1;
    char tmp[sizeof(STATE_PATH)+32];
    snprintf(tmp,sizeof(tmp),"%s.tmp.%ld",STATE_PATH,(long)getpid());
    int fd=open(tmp,O_WRONLY|O_CREAT|O_EXCL,0600);
    if(fd<0) return -1;
    char buf[32]; int len=snprintf(buf,sizeof(buf),"%u\n",value);
    ssize_t written=write(fd,buf,(size_t)len);
    int ok=(written==len && fsync(fd)==0);
    int saved=errno;
    if(close(fd)<0) ok=0;
    if(ok && rename(tmp,STATE_PATH)<0) { ok=0; saved=errno; }
    if(!ok) { unlink(tmp); errno=saved?saved:EIO; return -1; }
    return 0;
}
static int load_limit(uint32_t *value) {
    FILE *f=fopen(STATE_PATH,"r"); if(!f) return -1;
    char buf[64]; int ok=fgets(buf,sizeof(buf),f)!=NULL;
    fclose(f);
    if(!ok) return -1;
    size_t n=strlen(buf); if(n && buf[n-1]=='\n') buf[n-1]='\0';
    return parse_limit(buf,value);
}
static int init_socket(void) {
    if(mkdir("/run/galaxy-power",0700)<0 && errno!=EEXIST) return -1;
    listen_fd=socket(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK,0);
    if(listen_fd<0) return -1;
    struct sockaddr_un addr={0}; addr.sun_family=AF_UNIX;
    snprintf(addr.sun_path,sizeof(addr.sun_path),"%s",SOCKET_PATH);
    /* Never remove another live daemon's socket. */
    int probe=socket(AF_UNIX,SOCK_STREAM,0);
    if(probe>=0) {
        if(connect(probe,(struct sockaddr *)&addr,sizeof(addr))==0) {
            close(probe); errno=EADDRINUSE; return -1;
        }
        close(probe);
    }
    unlink(SOCKET_PATH);
    if(bind(listen_fd,(struct sockaddr *)&addr,sizeof(addr))<0) return -1;
    socket_owned=1;
    chmod(SOCKET_PATH,0600);
    if(listen(listen_fd,8)<0) return -1;
    return 0;
}
static void handle_commands(void) {
    /* At most 8 commands per cycle, so management cannot monopolize the loop. */
    for(int i=0;i<8;i++) {
        int fd=accept(listen_fd,NULL,NULL);
        if(fd<0) { if(errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR) perror("accept"); break; }
        struct pollfd pfd={.fd=fd,.events=POLLIN};
        char req[128]={0};
        int pr=poll(&pfd,1,10);
        ssize_t n=(pr>0 && (pfd.revents&POLLIN))?read(fd,req,sizeof(req)-1):-1;
        if(n>0) {
            req[n]='\0';
            char *newline=strchr(req,'\n'); if(newline) *newline='\0';
            if(strcmp(req,"GET")==0) {
                dprintf(fd,"OK %u\n",total_limit);
            } else if(strncmp(req,"SET ",4)==0) {
                uint32_t proposed;
                if(parse_limit(req+4,&proposed)<0) {
                    dprintf(fd,"ERR invalid limit\n");
                } else if(save_limit(proposed)<0) {
                    dprintf(fd,"ERR could not persist limit: %s\n",strerror(errno));
                } else {
                    total_limit=proposed;
                    printf("[GALAXY] Limit changed to %u W\n",total_limit);
                    dprintf(fd,"OK %u\n",total_limit);
                }
            } else dprintf(fd,"ERR unknown command\n");
        }
        close(fd);
    }
}
static void sleep_until(struct timespec deadline) {
    while(running) {
        int rc=clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&deadline,NULL);
        if(rc==0) break;
        if(rc!=EINTR) { fprintf(stderr,"[GALAXY] clock_nanosleep: %s\n",strerror(rc)); running=0; break; }
    }
}
int main(int argc,char **argv) {
    uint32_t initial;
    if(argc>2 || (argc==2 && parse_limit(argv[1],&initial)<0)) {
        fprintf(stderr,"Usage: %s [INITIAL_TOTAL_LIMIT_W]\n",argv[0]); return EXIT_FAILURE;
    }
    if(argc==1 && load_limit(&initial)<0) {
        fprintf(stderr,"[GALAXY] No saved limit; supply INITIAL_TOTAL_LIMIT_W\n"); return EXIT_FAILURE;
    }
    total_limit=initial;
    struct sigaction sa={0}; sa.sa_handler=signal_handler; sigemptyset(&sa.sa_mask);
    if(sigaction(SIGINT,&sa,NULL)!=0 || sigaction(SIGTERM,&sa,NULL)!=0) { perror("sigaction"); return EXIT_FAILURE; }
    setvbuf(stdout,NULL,_IOLBF,0);
    printf("[GALAXY] Continuous power daemon v3; total limit=%u W\n",total_limit);
    if(open_devices()<0) { close_all(); return EXIT_FAILURE; }
    if(init_socket()<0) { perror("control socket"); close_all(); return EXIT_FAILURE; }
    if(argc==2 && save_limit(total_limit)<0) { perror("save initial limit"); close_all(); return EXIT_FAILURE; }
    uint64_t iteration=0;
    while(running) {
        struct timespec cycle_start,cycle_end,read_start,read_end,dist_start,dist_end;
        double power[NUM_PSU]={0},total=0;
        int valid=1,sent=0,failed=0;
        /* Apply queued changes only at cycle boundary, never midway through 32 ASIC writes. */
        handle_commands();
        uint16_t limit_per_asic=(uint16_t)(total_limit/NUM_ASIC);
        clock_gettime(CLOCK_MONOTONIC,&cycle_start); read_start=cycle_start;
        iteration++;
        for(int i=0;i<NUM_PSU;i++) {
            int rc=read_psu(i,&power[i]); int saved_errno=errno;
            if(rc<0) {
                fprintf(stderr,"[GALAXY] iter=%llu PSU%d bus=%d ERROR: %s\n",
                        (unsigned long long)iteration,i+1,psu_buses[i],strerror(saved_errno)); valid=0;
            } else if(power[i]<0 || power[i]>100000) {
                fprintf(stderr,"[GALAXY] iter=%llu PSU%d invalid power %.1f W\n",
                        (unsigned long long)iteration,i+1,power[i]); valid=0;
            } else total+=power[i];
        }
        clock_gettime(CLOCK_MONOTONIC,&read_end);
        if(valid && total/NUM_ASIC<=UINT16_MAX) {
            uint16_t measured=(uint16_t)(total/NUM_ASIC);
            uint32_t packed=((uint32_t)limit_per_asic<<16)|measured;
            clock_gettime(CLOCK_MONOTONIC,&dist_start);
            for(int u=0;u<NUM_UBB && running;u++) {
                for(int a=0;a<ASIC_PER_UBB && running;a++) {
                    uint8_t addr=ASIC_BASE_ADDR+a;
                    int rc=send_power(ubb_fd[u],addr,packed);
                    if(rc==0) sent++;
                    else { int saved_errno=errno; failed++;
                        fprintf(stderr,"[ASIC] iter=%llu UBB%d ASIC%d bus=%d addr=0x%02X ERROR stage=%d: %s\n",
                                (unsigned long long)iteration,u+1,a+1,ubb_buses[u],addr,rc,strerror(saved_errno)); }
                }
            }
            clock_gettime(CLOCK_MONOTONIC,&dist_end);
            clock_gettime(CLOCK_MONOTONIC,&cycle_end);
            (void)dist_start; (void)dist_end; (void)sent; (void)failed;
        } else {
            clock_gettime(CLOCK_MONOTONIC,&cycle_end);
            fprintf(stderr,"[GALAXY] iter=%llu INVALID PSU DATA - no ASIC writes; read=%.3f ms\n",
                    (unsigned long long)iteration,elapsed_ms(read_start,read_end));
        }
        (void)cycle_end;
        struct timespec deadline=cycle_start;
        deadline.tv_nsec+=PERIOD_NS;
        if(deadline.tv_nsec>=1000000000L) { deadline.tv_sec++; deadline.tv_nsec-=1000000000L; }
        sleep_until(deadline);
    }
    close_all(); printf("[GALAXY] Power daemon stopped\n"); return EXIT_SUCCESS;
}
