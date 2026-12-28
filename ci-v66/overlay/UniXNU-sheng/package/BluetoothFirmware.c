/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include "BluetoothFirmware.h"
extern volatile int native_gpu_addon_stage;
static bool hex_digit(char c) {return (c>='0' && c<='9') || (c>='a' && c<='f');}
static bool firmware_name(const char *name) {
    if(!name || strncmp(name,"qca/",4))return false;
    name+=4;
    if(strlen(name)==13 && !strncmp(name,"hmtbtfw",7) && hex_digit(name[7]) && hex_digit(name[8]) &&
        !strcmp(name+9,".tlv"))return true;
    if(strncmp(name,"hmtnv",5) || strlen(name)<11 || !hex_digit(name[5]) || !hex_digit(name[6]))return false;
    if(!strcmp(name+7,".bin"))return true;
    if(name[7]!='.' || name[8]!='b')return false;
    size_t length=strlen(name+9);if(length<2 || length>4)return false;
    for(size_t i=9;name[i];i++)if(!hex_digit(name[i]))return false;
    return true;
}
int sheng_bt_firmware_read(const char *name,uint8_t **data,size_t *size) {
    if(!data || !size)return EINVAL;
    *data=NULL;*size=0;
    if(!firmware_name(name))return ENOENT;
    if(native_gpu_addon_stage<1)return EAGAIN;
    const char *leaf=name+4;
    char nvm_override[16]={0};
    if(!strcmp(leaf,"hmtnv20.bin")) {
        /* WCN7850 on Xiaomi Pad 6S Pro (sheng, chip-id=2 / qmi-board-id=0xff) reports unprogrammed OTP board_id,
         * causing btqca to fall back to generic hmtnv20.bin (RF port 0x0b -> ~65 dB isolation loss, -94..-108 dBm).
         * Route the fallback to hmtnv20.b201 (chip-id=2 shared 2.4G RF port 0x09) unless overridden by bt-nvm=. */
        if(PE_parse_boot_argn("bt-nvm",nvm_override,sizeof(nvm_override))) {
            if(!strcmp(nvm_override,"bin"))leaf="hmtnv20.bin";
            else if(!strcmp(nvm_override,"b202"))leaf="hmtnv20.b202";
            else if(!strcmp(nvm_override,"b10f"))leaf="hmtnv20.b10f";
            else if(!strcmp(nvm_override,"b112"))leaf="hmtnv20.b112";
            else leaf="hmtnv20.b201";
        } else {
            leaf="hmtnv20.b201";
        }
    }
    char path[160];snprintf(path,sizeof(path),"%s/%s",SHENG_BT_FIRMWARE_ROOT,leaf);
    vfs_context_t ctx=vfs_context_kernel();vnode_t vp=NULL;
    int error=vnode_open(path,FREAD,0,0,&vp,ctx);
    if(error==ENOENT && leaf!=name+4) {
        leaf=name+4;
        snprintf(path,sizeof(path),"%s/%s",SHENG_BT_FIRMWARE_ROOT,leaf);
        error=vnode_open(path,FREAD,0,0,&vp,ctx);
    }
    uint8_t *buffer=NULL;size_t length=0;
    if(!error) {
        struct vnode_attr va;VATTR_INIT(&va);VATTR_WANTED(&va,va_data_size);
        error=vnode_getattr(vp,&va,ctx);
        if(!error && (vnode_vtype(vp)!=VREG || !va.va_data_size || va.va_data_size>4u*1024*1024))error=EINVAL;
        if(!error) {
            length=(size_t)va.va_data_size;buffer=IOMallocData(length);
            if(!buffer)error=ENOMEM;
            else {
                int resid=0;
                error=vn_rdwr(UIO_READ,vp,(caddr_t)buffer,(int)length,0,UIO_SYSSPACE,IO_NOAUTH,
                    vfs_context_ucred(ctx),&resid,vfs_context_proc(ctx));
                if(!error && resid)error=EIO;
            }
        }
    }
    if(vp)vnode_close(vp,FREAD,ctx);
    static unsigned bt_fw_logs=0;
    if(bt_fw_logs<16) {
        ++bt_fw_logs;
        IOLog("sheng-bt-fw: request=%s resolved=%s bytes=%zu err=%d\n",name,leaf,length,error);
    }
    if(error){if(buffer)IOFreeData(buffer,length);return error;}
    *data=buffer;*size=length;return 0;
}
void sheng_bt_firmware_release(uint8_t *data,size_t size) {if(data)IOFreeData(data,size);}
