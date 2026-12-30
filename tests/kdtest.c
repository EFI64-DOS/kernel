// SPDX-License-Identifier: MIT
#include <driver.h>
#include <errno.h>
#include <poll.h>
#include <sys/ioctl.h>

static int opens;
static int start(void *p,int flags) { opens++; return 0; }
static int stop(void *p) { opens--; return 0; }
static ssize_t get(void *p,void *buf,size_t n,off_t at) {
    if (at<0 || at>=8192) return 0;
    if (n>8192-at) n=8192-at;
    for (size_t i=0;i<n;i++) ((char *)buf)[i]=((char *)p)[at+i];
    return n;
}
static ssize_t put(void *p,const void *buf,size_t n,off_t at) {
    if (at<0 || at>=8192) return -ENOSPC;
    if (n>8192-at) n=8192-at;
    for (size_t i=0;i<n;i++) ((char *)p)[at+i]=((const char *)buf)[i];
    return n;
}
static long query(void *p,unsigned long op,void *arg) {
    if (op!=_IOR('K',1,int)) return -ENOTTY;
    *(int *)arg=opens;
    return 0;
}
static int ready(void *p,int events) { return events&(POLLIN|POLLOUT); }
static void *map(void *p,size_t n,int prot,off_t at) {
    if (at<0 || at>=8192 || n>8192-at) return NULL;
    return (char *)p+at;
}
static const edos_dev_ops_t ops={start,stop,get,put,query,ready,map};

int edos_driver(const edos_driver_api_t *api,int action) {
    if (api->abi!=EDOS_DRIVER_ABI) return -EINVAL;
    if (action==EDOS_DRIVER_UNLOAD)
        return api->unregister_device(api->owner,"kdtest");
    void *p=api->alloc_pages(api->owner,8192);
    if (!p) return -ENOMEM;
    return api->register_device(api->owner,"kdtest",&ops,p);
}
