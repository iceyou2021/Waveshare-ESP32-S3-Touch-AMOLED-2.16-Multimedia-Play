#include "media_transfer.h"
#include "files_ui.h"
#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "driver/usb_serial_jtag.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static bool receive(void *data,size_t bytes)
{
    size_t offset=0;
    int64_t deadline=esp_timer_get_time()+5000000;
    while(offset<bytes && esp_timer_get_time()<deadline) {
        int count=usb_serial_jtag_read_bytes((uint8_t *)data+offset,bytes-offset,pdMS_TO_TICKS(100));
        if(count>0) { offset+=count; deadline=esp_timer_get_time()+5000000; }
    }
    return offset==bytes;
}
static uint32_t le32(const uint8_t *p) { return p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }

static bool receive_chunk(uint8_t *buffer, size_t count, uint32_t offset)
{
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (receive(buffer, count)) return true;
        if (attempt == 2) break;
        // The sender waits for our response before transmitting the next block.
        // Discard a late tail before asking it to send this block again.
        for (unsigned drain = 0; drain < 4; ++drain)
            if (usb_serial_jtag_read_bytes(buffer, count, pdMS_TO_TICKS(50)) <= 0) break;
        printf("FILE_RETRY %lu\n", (unsigned long)offset);
        fflush(stdout);
    }
    return false;
}

esp_err_t media_transfer_receive(void)
{
    uint8_t header[9], buffer[4096];
    // Lyrics sit next to their track, books are picked up from the card root.
    // The player replaces the audio suffix with .lrc in the same folder, so a
    // lyric file must land in media_directory rather than the card root.
    static const char media_directory[] = "/sdcard/MediaDemo/";
    static const char text_directory[] = "/sdcard/";
    static const char pet_directory[] = "/sdcard/pet/";
    char name[256], path[sizeof(media_directory) + sizeof(name) - 1];
    if(!receive(header,sizeof(header))) { puts("FILE_ERROR header_timeout"); return ESP_FAIL; }
    uint32_t length=le32(header+1), expected_crc=le32(header+5);
    if(!header[0] || !length || length>64*1024*1024 || !receive(name,header[0])) {
        puts("FILE_ERROR invalid_header"); return ESP_ERR_INVALID_ARG;
    }
    name[header[0]]=0;
    for (unsigned i = 0; i < header[0]; ++i) {
        unsigned char c = (unsigned char)name[i];
        // FatFs validates UTF-8. Restrict ASCII to a single safe path component.
        if (c >= 0x80 || isalnum(c) || c == '_' || c == '-' || c == '.' || c == ' ') continue;
        puts("FILE_ERROR invalid_name");
        return ESP_ERR_INVALID_ARG;
    }
    const char *ext=strrchr(name,'.');
    bool book_file = ext && !strcasecmp(ext,".txt");
    bool lyric_file = ext && !strcasecmp(ext,".lrc");
    bool pet_file = ext && !strcasecmp(ext,".pet");
    if(name[0]=='.' || name[0]==' ' || !ext ||
       (!book_file && !lyric_file && !pet_file && strcasecmp(ext,".avi") && strcasecmp(ext,".jpg") &&
        strcasecmp(ext,".jpeg") && strcasecmp(ext,".png") && strcasecmp(ext,".mp3") &&
        strcasecmp(ext,".wav"))) {
        puts("FILE_ERROR unsupported_name"); return ESP_ERR_INVALID_ARG;
    }
    // A fresh card may not have the media folder yet; EEXIST is harmless.
    const char *directory = book_file ? text_directory :
                            pet_file ? pet_directory : media_directory;
    mkdir(directory, 0775);
    snprintf(path,sizeof(path),"%s%s",directory,name);
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL,0664);
    if(fd<0) { puts("FILE_ERROR exists_or_card_unavailable"); return ESP_FAIL; }
    puts("FILE_READY");
    fflush(stdout);
    uint32_t offset=0,crc=0;
    const char *failure = "incomplete_or_crc";
    int write_error = 0;
    while(offset<length) {
        size_t count=length-offset>sizeof(buffer)?sizeof(buffer):length-offset;
        if (!receive_chunk(buffer,count,offset)) {
            failure = "receive_timeout";
            break;
        }
        ssize_t written = write(fd,buffer,count);
        if (written != (ssize_t)count) {
            failure = written < 0 ? "sd_write_failed" : "sd_short_write";
            write_error = written < 0 ? errno : 0;
            break;
        }
        crc=esp_rom_crc32_le(crc,buffer,count);
        offset+=count;
        printf("FILE_CHUNK %lu\n",(unsigned long)offset);
        fflush(stdout);
    }
    bool valid=offset==length && crc==expected_crc;
    if (valid && fsync(fd) != 0) {
        valid = false;
        failure = "sd_sync_failed";
        write_error = errno;
    }
    close(fd);
    if(!valid) {
        unlink(path);
        printf("FILE_ERROR %s bytes=%lu crc=%08lx errno=%d\n",failure,(unsigned long)offset,
               (unsigned long)crc,write_error);
        return ESP_FAIL;
    }
    printf("FILE_DONE %lu %08lx\n",(unsigned long)offset,(unsigned long)crc);
    fflush(stdout);
    return ESP_OK;
}
