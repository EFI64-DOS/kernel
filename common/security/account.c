// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
#include "account.h"
#include "user.h"
#include "fs.h"
#include "dev.h"
#undef _MSC_VER
#include "port_shadow.h"
#include "offline_hash.h"
#include "clock.h"
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>

static void hex(char *out,const unsigned char *data,unsigned length) {
    const char *digits="0123456789abcdef";
    while (length--) {
        *out++=digits[*data>>4];
        *out++=digits[*data++&15];
    }
    *out=0;
}

static int digest(char out[65],const char *salt,const char *password) {
    unsigned char data[256],result[32];
    size_t n=strlen(salt),m=strlen(password);
    if (!n || n+m>sizeof data) return EINVAL;
    memcpy(data,salt,n);
    memcpy(data+n,password,m);
    struct sha256 h;
    sha256_init(&h);
    sha256_update(&h,data,n+m);
    sha256_sum(&h,result);
    SecureClear(&h,sizeof h);
    SecureClear(data,sizeof data);
    hex(out,result,sizeof result);
    return 0;
}

static int profile(OsAccount *a) {
    if (!*a->name || !strcmp(a->name,".") || !strcmp(a->name,"..") ||
        strpbrk(a->name,"/:\\")) return EINVAL;
    snprintf(a->home,sizeof a->home,"/home/%s",a->name);
    return FsEnsureHome(a->home,a->uid,a->gid);
}

enum { LIMIT=32768, ROUNDS=600000 };
typedef struct { char data[LIMIT+1]; unsigned len; } Table;
typedef struct { Table users,secrets; } Accounts;

long shadowDay(void) {
    struct timespec t;
    return clock_gettime(CLOCK_REALTIME,&t) ? -1 : t.tv_sec/86400;
}

static int load(Table *t,const char *path,int secret) {
    FsDirEntry file;
    if (!FsFindPath((CHAR8 *)path,&file)) return ENOENT;
    if (file.uid || file.IsDirectory || file.FileSize>LIMIT ||
        (secret==2 ? file.permissions!=0440 && file.permissions!=0600 :
         file.permissions!=0600 && (secret || file.permissions!=0644))) return EPERM;
    t->len=file.FileSize;
    if (FsReadFile(&file,(UINT8 *)t->data,t->len)!=t->len ||
        memchr(t->data,0,t->len)) return EIO;
    t->data[t->len]=0;
    return 0;
}

static int append(Table *t,const char *row) {
    size_t n=strlen(row);
    if (n+1>LIMIT-t->len) return ENOSPC;
    memcpy(t->data+t->len,row,n);
    t->len+=n;
    t->data[t->len++]='\n';
    t->data[t->len]=0;
    return 0;
}

// Convert the old private name:salt:hash:uid:gid:home:shell records in memory.
// Publish the protected file first. A failed second rename leaves the original
// private database authoritative and the next operation can retry.
static int convert(Accounts *db) {
    Table legacy=db->users;
    db->users.len=db->secrets.len=0;
    char *next;
    for (char *s=legacy.data;s;s=next) {
        next=stpsep(s,"\n");
        if (!*s) continue;
        stpsep(s,"\r");
        char *f[7],row[512];
        if (strsep2arr(s,":",7,f)!=7 || strlen(f[1])!=32 || strlen(f[2])!=64) return EINVAL;
        int n=snprintf(row,sizeof row,"%s:x:%s:%s::%s:%s",f[0],f[3],f[4],f[5],f[6]);
        if (n<0 || n>=sizeof row || append(&db->users,row)) return ENOSPC;
        n=snprintf(row,sizeof row,"%s:$legacy$%s$%s:::::::",f[0],f[1],f[2]);
        if (n<0 || n>=sizeof row || append(&db->secrets,row)) return ENOSPC;
    }
    return 0;
}

static int derive(char out[65],const char *salt,const char *password) {
    unsigned char hash[32];
    AccountKey(hash,password,salt,ROUNDS);
    hex(out,hash,sizeof hash);
    SecureClear(hash,sizeof hash);
    return 0;
}

void AccountEncode(char encoded[160],const char *password,const unsigned char bytes[16]) {
    char salt[33],hash[65];
    hex(salt,bytes,16);
    derive(hash,salt,password);
    snprintf(encoded,160,"$pbkdf2-sha256$%u$%s$%s",ROUNDS,salt,hash);
    SecureClear(hash,sizeof hash);
}

static int different(const char *a,const char *b,size_t n) {
    volatile unsigned diff=0;
    while (n--) diff|=(unsigned char)*a++ ^ (unsigned char)*b++;
    return diff!=0;
}

static int verify(const char *stored,const char *password) {
    char salt[33],check[65];
    const char *prefix="$pbkdf2-sha256$600000$";
    int old=!strncmp(stored,"$legacy$",8);
    if (!*password || (!old && strncmp(stored,prefix,strlen(prefix)))) return EACCES;
    stored+=old?8:strlen(prefix);
    if (strlen(stored)!=97 || stored[32]!='$') return EACCES;
    memcpy(salt,stored,32); salt[32]=0;
    int rc=old?digest(check,salt,password):derive(check,salt,password);
    if (!rc && different(check,stored+33,64)) rc=EACCES;
    SecureClear(check,sizeof check);
    return rc;
}

// Required modules in the local PAM stack. The syscall grants credentials
// only when every module succeeds. No user process supplies policy or code.
typedef struct {
    unsigned op;
    OsAccount *user;
    struct passwd *pw;
    struct spwd *sp;
} Transaction;

int PamPolicy(unsigned op,const OsAccount *a);

static int pamAccount(Transaction *t) {
    if (t->op==ACCOUNT_PROFILE || (t->op==ACCOUNT_SU && !UserUid())) return 0;
    if (!UserUid() && t->op>=ACCOUNT_CHANGE) {
        if (t->op==ACCOUNT_CHANGE_EXPIRED && isexpired(t->pw,t->sp)!=1) return EINVAL;
        return 0;
    }
    if (t->sp->sp_pwdp[0]=='!' || t->sp->sp_pwdp[0]=='*') return EACCES;
    int age=isexpired(t->pw,t->sp);
    if (age>=2 || (age && t->op<=ACCOUNT_SU)) return EACCES;
    if (t->op==ACCOUNT_CHANGE_EXPIRED && !age) return EINVAL;
    if (t->op>=ACCOUNT_CHANGE && t->sp->sp_min>0 &&
        shadowDay()-t->sp->sp_lstchg<t->sp->sp_min) return EPERM;
    return 0;
}

static int pamUnix(Transaction *t) {
    if (t->op==ACCOUNT_PROFILE || (t->op!=ACCOUNT_LOGIN && !UserUid())) return 0;
    if (t->op>=ACCOUNT_CHANGE && t->user->uid!=UserUid()) return EPERM;
    return verify(t->sp->sp_pwdp,t->user->password);
}

static int pamNoLogin(Transaction *t) {
    if (t->op>ACCOUNT_SU || !t->user->uid) return 0;
    FsDirEntry e;
    return FsFindPath((CHAR8 *)"C:/etc/nologin",&e)?EACCES:0;
}

static int pamSession(Transaction *t) {
    if (t->op==ACCOUNT_PROFILE || (t->op<=ACCOUNT_SU && !strcmp(t->user->home,"/")))
        return profile(t->user);
    return 0;
}

static int authenticate(Transaction *t) {
    static int (*const required[])(Transaction *)={pamAccount,pamNoLogin,pamUnix,pamSession};
    for (unsigned i=0;i<countof(required);i++) {
        int rc=required[i](t);
        if (rc) return rc;
    }
    return 0;
}

static int lookup(Accounts *db,OsAccount *a,unsigned op,int create,struct passwd *pw,char *row) {
    int found=0;
    for (const char *p=db->users.data;*p;) {
        size_t n=strcspn(p,"\n");
        if (!n || n>=512) return EINVAL;
        memcpy(row,p,n); row[n]=0;
        p+=n; if (*p) p++;
        struct passwd *entry=sgetpwent(row);
        if (!entry || strcmp(entry->pw_passwd,"x")) return EINVAL;
        if (create && entry->pw_uid==a->uid) return EEXIST;
        if (op==ACCOUNT_PROFILE ? entry->pw_uid!=UserUid() : strcmp(entry->pw_name,a->name)) continue;
        if (create || found++) return EEXIST;
        if (strlen(entry->pw_name)>=sizeof a->name || strlen(entry->pw_dir)>=sizeof a->home ||
            strlen(entry->pw_shell)>=sizeof a->shell || *entry->pw_dir!='/' || *entry->pw_shell!='/') return EINVAL;
        a->uid=entry->pw_uid; a->gid=entry->pw_gid;
        strcpy(a->name,entry->pw_name);
        strcpy(a->home,entry->pw_dir);
        strcpy(a->shell,entry->pw_shell);
    }
    if (!found && !create) return EACCES;
    *pw=(struct passwd){.pw_name=a->name,.pw_passwd="x",.pw_uid=a->uid,.pw_gid=a->gid,
                        .pw_dir=a->home,.pw_shell=a->shell};
    return 0;
}

static void days(char *dst,long n) {
    if (n<0) *dst=0;
    else snprintf(dst,16,"%ld",n);
}

static int update(Accounts *db,OsAccount *a,unsigned op,int create,int legacy) {
    char line[512],secret[512];
    struct passwd pw;
    int rc=lookup(db,a,op,create,&pw,line);
    if (rc) return rc;
    Table *table=&db->secrets;
    unsigned start=table->len,end=start;
    struct spwd sp={.sp_pwdp="!",.sp_max=-1,.sp_warn=7,.sp_expire=-1,.sp_inact=-1,.sp_lstchg=-1};
    int found=0;
    for (unsigned i=0;i<table->len;) {
        unsigned n=strcspn(table->data+i,"\n"),first=i;
        if (!n || n>=sizeof line) return EINVAL;
        memcpy(line,table->data+i,n); line[n]=0;
        i+=n+(i+n<table->len);
        if (strncmp(line,a->name,strlen(a->name)) || line[strlen(a->name)]!=':') continue;
        if (found++) return EINVAL;
        memcpy(secret,line,n+1);
        struct spwd *entry=sgetspent(secret);
        if (!entry) return EINVAL;
        sp=*entry;
        start=first; end=i;
    }
    if ((rc=PamPolicy(op,a))) return rc;
    if (!create) {
        if (!found) return EACCES;
        Transaction tx={op,a,&pw,&sp};
        if ((rc=authenticate(&tx))) return rc;
        if (op==ACCOUNT_PROFILE) return 0;
        if (op==ACCOUNT_STATUS) {
            a->uid=*sp.sp_pwdp=='!';
            a->gid=sp.sp_max;
            return 0;
        }
        if (op<=ACCOUNT_SU && (strncmp(sp.sp_pwdp,"$legacy$",8) ||
            (op==ACCOUNT_SU && !UserUid()))) return 0;
    } else {
        if (a->uid>=UINT16_MAX || a->gid>=UINT16_MAX || !is_valid_user_name(a->name,false) ||
            (!a->uid && strcmp(a->name,"root")) || (a->uid && !strcmp(a->name,"root"))) return EINVAL;
        if ((rc=profile(a))) return rc;
        strcpy(a->shell,"/bin/sh.exe");
        snprintf(line,sizeof line,"%s:x:%u:%u::%s:%s",a->name,a->uid,a->gid,a->home,a->shell);
        if ((rc=append(&db->users,line))) return rc;
        sp.sp_pwdp="!";
    }
    char encoded[160];
    if (op==ACCOUNT_LOCK) {
        if (!a->uid) return EPERM;
        if (*sp.sp_pwdp=='!') return 0;
        if (strlen(sp.sp_pwdp)+1>=sizeof encoded) return EINVAL;
        snprintf(encoded,sizeof encoded,"!%s",sp.sp_pwdp);
        sp.sp_pwdp=encoded;
    } else if (op==ACCOUNT_UNLOCK) {
        if (*sp.sp_pwdp!='!' || sp.sp_pwdp[1]!='$') return EINVAL;
        sp.sp_pwdp++;
    } else if (op==ACCOUNT_MAX_DAYS || op==ACCOUNT_EXPIRE) {
        long value;
        if (!a->uid || parse_days(&value,a->replacement)) return EINVAL;
        if (op==ACCOUNT_MAX_DAYS) sp.sp_max=value;
        else sp.sp_expire=value;
    } else if (op!=ACCOUNT_ADD_LOCKED) {
        const char *password=op<=ACCOUNT_SU?a->password:a->replacement;
        unsigned char bytes[16];
        if (!*password) return EINVAL;
        if (DevRandom(bytes,sizeof bytes)!=sizeof bytes) {
            // An authenticated legacy login may precede availability of
            // entropy. Defer rehashing, never create a weak new verifier.
            return op<=ACCOUNT_SU ? 0:ENODEV;
        }
        AccountEncode(encoded,password,bytes);
        sp.sp_pwdp=encoded;
        sp.sp_lstchg=shadowDay();
    }
    char fields[6][16];
    long values[]={sp.sp_lstchg,sp.sp_min,sp.sp_max,sp.sp_warn,sp.sp_inact,sp.sp_expire};
    for (int i=0;i<6;i++) days(fields[i],values[i]);
    int n=snprintf(line,sizeof line,"%s:%s:%s:%s:%s:%s:%s:%s:\n",a->name,sp.sp_pwdp,
        fields[0],fields[1],fields[2],fields[3],fields[4],fields[5]);
    if (n<0 || n>=sizeof line || table->len-(end-start)+n>LIMIT) return ENOSPC;
    memmove(table->data+start+n,table->data+end,table->len-end);
    memcpy(table->data+start,line,n);
    table->len=table->len-(end-start)+n;
    rc=FsPublishAccounts(1,table->data,table->len);
    if (!rc && (create || legacy)) rc=FsPublishAccounts(0,db->users.data,db->users.len);
    return rc;
}

typedef struct { int feedback, lecture; } SudoDefaults;

static int sudoPolicy(Table *t,SudoDefaults *policy) {
    int rc=load(t,"C:/etc/sudoers",2);
    if (rc) return rc;
    int allow=0;
    char *next;
    for (char *line=t->data;line;line=next) {
        next=stpsep(line,"\n");
        line+=strspn(line," \t");
        if (!*line || *line=='#') continue;
        char *fields[5];
        unsigned n=0;
        while (*line && n<5) {
            fields[n++]=line;
            line+=strcspn(line," \t\r");
            if (*line) { *line++=0; line+=strspn(line," \t\r"); }
        }
        if (n==4 && !strcmp(fields[0],"Defaults") && !strcmp(fields[1],"lecture") &&
            !strcmp(fields[2],"=") && !strcmp(fields[3],"once")) {
            policy->lecture=1;
            continue;
        }
        if (n==2 && !strcmp(fields[0],"Defaults")) {
            if (!strcmp(fields[1],"pwfeedback")) policy->feedback=1;
            else if (!strcmp(fields[1],"!pwfeedback")) policy->feedback=0;
            else return EINVAL;
            continue;
        }
        if (n!=3 || (strcmp(fields[1],"ALL=(ALL:ALL)") && strcmp(fields[1],"ALL=(ALL)")) ||
            strcmp(fields[2],"ALL")) return EINVAL;
        if (!strcmp(fields[0],"%admin")) allow=1;
        else if (strcmp(fields[0],"root")) return EINVAL;
    }
    return allow ? 0 : EACCES;
}

// The supported sudoers policy grants unrestricted root commands to admin.
// Parse in the kernel so a caller cannot forge a userland policy result.
static int adminPolicy(Table *t,const char *name,SudoDefaults *policy) {
    int rc=load(t,"C:/etc/group",0);
    if (rc) return rc;
    int found=0,member=0;
    char *next;
    for (char *line=t->data;line;line=next) {
        next=stpsep(line,"\n");
        if (strncmp(line,"admin:",6)) continue;
        if (found++) return EINVAL;
        char *members=stpsep(line+6,":");
        if (!members || !(members=stpsep(members,":"))) return EINVAL;
        stpsep(members,"\r");
        while (members) {
            char *rest=stpsep(members,",");
            if (!strcmp(members,name)) member=1;
            members=rest;
        }
    }
    if (!member) return EACCES;
    return sudoPolicy(t,policy);
}

// Only record a successful sudo authorization. A missing or unwritable
// marker can repeat the reminder but never grants access.
static int alreadyLectured(void) {
    char path[64];
    FsDirEntry entry;
    snprintf(path,sizeof path,"C:/etc/.sudo-lectured-%u",(unsigned)UserUid());
    if (FsFindPath((CHAR8 *)path,&entry))
        return !entry.IsDirectory && !entry.uid && !(entry.permissions&0022);
    return 0;
}

static int processAccount(unsigned op,OsAccount *a) {
    // Query only the prompt setting. This never authenticates a user.
    if (op==ACCOUNT_PWFEEDBACK || op==ACCOUNT_LECTURE) {
        Table *t=malloc(sizeof *t);
        if (!t) return ENOMEM;
        SudoDefaults policy={0};
        int rc=sudoPolicy(t,&policy);
        free(t);
        if (rc) return rc;
        if (op==ACCOUNT_LECTURE)
            return policy.lecture && !alreadyLectured() ? 0 : ENOENT;
        return policy.feedback ? 0 : ENOENT;
    }
    if (op==ACCOUNT_PROFILE) {
        memset(a,0,sizeof *a);
        if (!UserUid() && !FsLoginRequired()) {
            strcpy(a->name,"root");
            return profile(a);
        }
    } else if (op>ACCOUNT_LAST || !*a->name || !memchr(a->name,0,sizeof a->name) ||
        !memchr(a->password,0,sizeof a->password) || !memchr(a->replacement,0,sizeof a->replacement) ||
        strpbrk(a->name,":\n\r/\\")) return EINVAL;
    if (op>=ACCOUNT_CREATE && op!=ACCOUNT_SUDO && op!=ACCOUNT_PROFILE && op!=ACCOUNT_CHANGE_EXPIRED && UserUid()) return EPERM;
    int create=op==ACCOUNT_CREATE || op==ACCOUNT_ADD_LOCKED;
    if (!FsIsEfs(2)) return EROFS;
    FsDirEntry entry;
    if (!FsFindPath((CHAR8 *)"C:/etc",&entry)) {
        if (!create || !FsCreateMode((CHAR8 *)"C:/etc",TRUE,&entry,0755)) return ENOENT;
    }
    if (!entry.IsDirectory || entry.uid || entry.permissions&0022) return EPERM;
    Accounts *db=calloc(1,sizeof *db);
    if (!db) return ENOMEM;
    int rc=load(&db->users,"C:/etc/passwd",0),legacy=0;
    if (rc==ENOENT && op==ACCOUNT_CREATE && !a->uid && !strcmp(a->name,"root")) rc=0;
    if (!rc && !db->users.len && !(op==ACCOUNT_CREATE && !a->uid && !strcmp(a->name,"root"))) rc=EINVAL;
    if (!rc && db->users.len) {
        char *colon=strchr(db->users.data,':');
        if (!colon) rc=EINVAL;
        else if (strncmp(colon,":x:",3)) { legacy=1; rc=convert(db); }
        else rc=load(&db->secrets,"C:/etc/shadow",1);
    }
    if (!rc && op==ACCOUNT_SUDO) {
        // Bind the supplied password to the real caller, never to argv or USER.
        struct passwd pw;
        char row[512];
        rc=lookup(db,a,ACCOUNT_PROFILE,0,&pw,row);
        if (!rc) rc=update(db,a,ACCOUNT_LOGIN,0,legacy);
        SudoDefaults policy={0};
        if (!rc) rc=adminPolicy(&db->users,a->name,&policy);
        if (!rc) {
            if (policy.lecture) FsRecordSudoLecture();
            a->uid=a->gid=0;
            strcpy(a->name,"root");
        }
    } else if (!rc) rc=update(db,a,op,create,legacy);
    SecureClear(db,sizeof *db);
    free(db);
    return rc;
}

int AccountRequest(unsigned op,OsAccount *a) {
    // Serialize read-modify-publish even across cooperative storage waits.
    static unsigned char busy;
    if (__atomic_test_and_set(&busy,__ATOMIC_ACQUIRE)) return EBUSY;
    int rc=processAccount(op,a);
    __atomic_clear(&busy,__ATOMIC_RELEASE);
    return rc;
}
