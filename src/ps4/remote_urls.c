/*
 * PS MTP Explorer Next
 * Original Author: nueex
 * Copyright (C) 2026 nueex
 * SPDX-License-Identifier: GPL-3.0-or-later
 * GNU GPL version 3 or later; see LICENSE and LICENSING.md.
 * WITHOUT ANY WARRANTY; see LICENSE.
 */
#include "remote_urls.h"
#include "preferences.h"
#include "file_store.h"
#include "psmtp/mtp.h"
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define REMOTE_URLS_MAX_FILE (PSMTP_REMOTE_URL_HISTORY * (PSMTP_REMOTE_URL_MAX + 2u))

int psmtp_remote_url_valid(const char *url){
    size_t scheme=0,len,authority;
    const unsigned char *p;
    if(!url)return 0;
    if(!strncmp(url,"http://",7))scheme=7;
    else if(!strncmp(url,"https://",8))scheme=8;
    else return 0;
    len=strlen(url);
    if(len<=scheme || len>=PSMTP_REMOTE_URL_MAX)return 0;
    authority=strcspn(url+scheme,"/?#");
    if(!authority || memchr(url+scheme,'@',authority))return 0;
    for(p=(const unsigned char *)url;*p;++p){
        if(*p<=32 || *p>=127 || *p=='#' || *p=='\\')return 0;
    }
    return 1;
}

void psmtp_remote_url_prefix(const char *url, char *out, size_t cap){
    size_t scheme=0,authority;
    if(!out || !cap)return;
    if(!url || (!strncmp(url,"http://",7)?(scheme=7):!strncmp(url,"https://",8)?(scheme=8):0)==0){
        snprintf(out,cap,"http://");
        return;
    }
    authority=strcspn(url+scheme,"/?#");
    if(!authority || scheme+authority+2>cap){
        snprintf(out,cap,"http://");
        return;
    }
    memcpy(out,url,scheme+authority);
    out[scheme+authority]='/';
    out[scheme+authority+1]=0;
}

static int hex_val(char c){
    if(c>='0' && c<='9')return c-'0';
    if(c>='a' && c<='f')return c-'a'+10;
    if(c>='A' && c<='F')return c-'A'+10;
    return -1;
}

void psmtp_remote_url_name(const char *url, char *out, size_t cap){
    size_t scheme=0,end,i,j=0;
    const char *start,*slash;
    if(!out || !cap)return;
    if(!url){snprintf(out,cap,"remote.pkg");return;}
    if(!strncmp(url,"http://",7))scheme=7;
    else if(!strncmp(url,"https://",8))scheme=8;
    end=strcspn(url+scheme,"?#");
    start=url+scheme;
    slash=NULL;
    for(i=0;i<end;++i)if(start[i]=='/')slash=start+i;
    if(!slash || (size_t)(slash+1-start)>=end){
        snprintf(out,cap,"remote.pkg");
        return;
    }
    start=slash+1;
    end=strcspn(start,"?#");
    for(i=0;i<end && j+1<cap;++i){
        char c=start[i];
        if(c=='%' && i+2<end){
            int hi=hex_val(start[i+1]),lo=hex_val(start[i+2]);
            if(hi>=0 && lo>=0){
                unsigned char d=(unsigned char)((hi<<4)|lo);
                if(d>=32 && d!=127 && d!='/' && d!='\\'){c=(char)d;i+=2;}
            }
        }
        if(c=='/' || c=='\\' || (unsigned char)c<32 || c==127)continue;
        out[j++]=c;
    }
    out[j]=0;
    if(!j)snprintf(out,cap,"remote.pkg");
}

int psmtp_remote_urls_load(char urls[PSMTP_REMOTE_URL_HISTORY][PSMTP_REMOTE_URL_MAX], size_t *count, FILE *log){
    char buffer[REMOTE_URLS_MAX_FILE+2];
    size_t used=0,found=0;
    int dir=-1,fd=-1,rc=0,error=0;
    psmtp_native_stat st;
    if(count)*count=0;
    if(!urls || !count)return MTP_STATE;
    memset(urls,0,PSMTP_REMOTE_URL_HISTORY*PSMTP_REMOTE_URL_MAX);
    dir=psmtp_native_directory("/",PSMTP_PREFERENCES_DIRECTORY);
    if(dir<0){if(errno==ENOENT)goto done;rc=MTP_FILESYSTEM;goto done;}
    fd=open(PSMTP_REMOTE_URLS_PATH,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0){if(errno==ENOENT)goto done;rc=MTP_FILESYSTEM;goto done;}
    if(psmtp_native_status(fd,&st)){rc=MTP_FILESYSTEM;goto done;}
    if(!S_ISREG(st.st_mode) || st.st_size<0 || (uint64_t)st.st_size>REMOTE_URLS_MAX_FILE){rc=MTP_PROTOCOL;goto done;}
    while(used<(size_t)st.st_size){
        ssize_t n=read(fd,buffer+used,(size_t)st.st_size-used);
        if(n<0){if(errno==EINTR)continue;rc=MTP_FILESYSTEM;goto done;}
        if(!n)break;
        used+=(size_t)n;
    }
    buffer[used]=0;
    if(memchr(buffer,0,used)){rc=MTP_PROTOCOL;goto done;}
    {
        char *cursor=buffer;
        while(*cursor && found<PSMTP_REMOTE_URL_HISTORY){
            char *nl=strchr(cursor,'\n');
            char *end=nl?nl:cursor+strlen(cursor);
            while(end>cursor && (end[-1]=='\r' || end[-1]==' ' || end[-1]=='\t'))--end;
            *end=0;
            if(psmtp_remote_url_valid(cursor)){
                size_t dup=0,k;
                for(k=0;k<found;++k)if(!strcmp(urls[k],cursor)){dup=1;break;}
                if(!dup)snprintf(urls[found++],PSMTP_REMOTE_URL_MAX,"%s",cursor);
            }
            if(!nl)break;
            cursor=nl+1;
        }
    }
    *count=found;
done:
    error=rc==MTP_FILESYSTEM?errno:0;
    if(fd>=0 && close(fd) && !rc){rc=MTP_FILESYSTEM;error=errno;}
    if(dir>=0 && close(dir) && !rc){rc=MTP_FILESYSTEM;error=errno;}
    if(log)fprintf(log,"stage=remote-urls-load status=%d count=%zu errno=%d\n",rc,found,error);
    errno=error;
    return rc;
}

int psmtp_remote_urls_save(const char *url, FILE *log){
    char existing[PSMTP_REMOTE_URL_HISTORY][PSMTP_REMOTE_URL_MAX];
    char out[REMOTE_URLS_MAX_FILE+1];
    size_t count=0,used=0,i;
    int dir=-1,fd=-1,created=0,rc=MTP_FILESYSTEM,error=0;
    size_t written=0;
    if(!psmtp_remote_url_valid(url))return MTP_UNSUPPORTED;
    (void)psmtp_remote_urls_load(existing,&count,NULL);
    {
        int n=snprintf(out+used,sizeof(out)-used,"%s\n",url);
        if(n<=0 || (size_t)n>=sizeof(out)-used)return MTP_LIMIT;
        used+=(size_t)n;
    }
    {
        size_t kept=1;
        for(i=0;i<count && kept<PSMTP_REMOTE_URL_HISTORY;++i){
            if(!strcmp(existing[i],url))continue;
            int n=snprintf(out+used,sizeof(out)-used,"%s\n",existing[i]);
            if(n<=0 || (size_t)n>=sizeof(out)-used)break;
            used+=(size_t)n;
            ++kept;
        }
    }
    dir=psmtp_native_directory("/",PSMTP_PREFERENCES_DIRECTORY);
    if(dir<0 && errno==ENOENT){
        if(mkdir(PSMTP_PREFERENCES_DIRECTORY,0755) && errno!=EEXIST)goto done;
        dir=psmtp_native_directory("/",PSMTP_PREFERENCES_DIRECTORY);
    }
    if(dir<0)goto done;
    if(unlink(PSMTP_REMOTE_URLS_TEMP) && errno!=ENOENT)goto done;
    fd=open(PSMTP_REMOTE_URLS_TEMP,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0666);
    if(fd<0)goto done;
    created=1;
    if(fchmod(fd,0666))goto done;
    while(written<used){
        ssize_t part=write(fd,out+written,used-written);
        if(part<0){if(errno==EINTR)continue;goto done;}
        if(!part){errno=EIO;goto done;}
        written+=(size_t)part;
    }
    if(fsync(fd))goto done;
    {int st=close(fd);fd=-1;if(st)goto done;}
    if(rename(PSMTP_REMOTE_URLS_TEMP,PSMTP_REMOTE_URLS_PATH))goto done;
    created=0;
    if(fsync(dir))goto done;
    rc=0;
done:
    error=rc?errno:0;
    if(fd>=0 && close(fd) && !rc){rc=MTP_FILESYSTEM;error=errno;}
    if(created && unlink(PSMTP_REMOTE_URLS_TEMP) && log)fprintf(log,"stage=remote-urls-temp-cleanup errno=%d\n",errno);
    if(dir>=0 && close(dir) && !rc){rc=MTP_FILESYSTEM;error=errno;}
    if(log)fprintf(log,"stage=remote-urls-save status=%d errno=%d\n",rc,error);
    errno=error;
    return rc;
}
