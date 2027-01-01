/*
 * A USB flash drive in the host port, mounted at USB_FLASH_MOUNT_POINT:
 * TinyUSB's mass-storage host under a FatFs disk of ours.
 *
 * The mount point is registered with the VFS at the first drive and stays:
 * unregistering would pull it from under programs with files open on it. A
 * drive pulled out turns the disk "not initialized" instead. FatFs checks
 * that before every call, so the open files fail cleanly, and those of an
 * earlier drive stay invalid when the next one is mounted.
 *
 * A transfer is asked for by the task that reads the file and run by the
 * TinyUSB task (usb_host_defer()), through a buffer the USB DMA can reach.
 */
#include <stdio.h>
#include <string.h>

#include "diskio_impl.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usbdev_priv.h"

/* Writing stays off until reading has been proven on real drives: a fault
 * in the USB driver would damage somebody's files. */
#define FLASH_WRITABLE 0

#define BUF_SIZE    8192  /* a SCSI command's worth of data */
#define TRANSFER_MS 10000 /* drives pause for seconds, at worst */
#define MAX_FILES   5
#define MOUNT_STACK 4096

static const char *TAG = "usb_flash";

static SemaphoreHandle_t s_lock; /* one transfer at a time */
static SemaphoreHandle_t s_done; /* given at its end */
static uint8_t *s_buf;           /* BUF_SIZE for DMA; kept, as a transfer that timed out may still use it */
static TaskHandle_t s_mounter;
static FATFS *s_fs; /* registered with the VFS */
static char s_drive[3]; /* "2:" */
static BYTE s_pdrv;

static volatile usb_flash_state_t s_state;
static volatile bool s_present; /* a drive that answers is plugged in */
static volatile bool s_init;    /* FatFs has initialized it since */
static volatile bool s_may_init; /* only while the mounter mounts */
static volatile uint32_t s_plug; /* counts the drives plugged in */
static uint8_t s_addr;
static uint32_t s_block, s_blocks; /* its block size and count */

/* The transfer under way */
static struct {
  volatile uint32_t seq; /* a completion with another number comes too late */
  bool write;
  uint32_t lba;
  uint16_t count;
  volatile bool ok;
} s_req;

usb_flash_state_t usb_flash_state(void) {
  return s_state;
}

/* ---- transfers ---------------------------------------------------------- */

static void finish(bool ok) { /* the TinyUSB task */
  s_req.ok = ok;
  s_req.seq++;
  xSemaphoreGive(s_done);
}

static bool on_complete(uint8_t dev_addr, tuh_msc_complete_data_t const *data) {
  (void)dev_addr;
  if (data->user_arg != s_req.seq) {
    return true;
  }
  msc_csw_t *csw = (msc_csw_t *)(uintptr_t)data->csw;
  bool ok = csw->signature == MSC_CSW_SIGNATURE && csw->tag == data->cbw->tag && csw->status == MSC_CSW_STATUS_PASSED &&
            csw->data_residue == 0;
  /* TinyUSB doesn't tell whether a new status came at all: leave no old one
   * that would pass for it */
  memset(csw, 0, sizeof(*csw));
  finish(ok);
  return true;
}

static void start(void *arg) { /* the TinyUSB task */
  uint32_t seq = (uint32_t)(uintptr_t)arg;
  if (seq != s_req.seq) {
    return;
  }
  bool ok = s_present && (s_req.write ? tuh_msc_write10(s_addr, 0, s_buf, s_req.lba, s_req.count, on_complete, seq)
                                      : tuh_msc_read10(s_addr, 0, s_buf, s_req.lba, s_req.count, on_complete, seq));
  if (!ok) {
    finish(false);
  }
}

/* Blocks between the drive and s_buf. Under s_lock. */
static bool transfer(bool write, uint32_t lba, uint16_t count) {
  if (!s_present) {
    return false;
  }
  xSemaphoreTake(s_done, 0);
  s_req.write = write;
  s_req.lba = lba;
  s_req.count = count;
  s_req.ok = false;
  if (!usb_host_defer(start, (void *)(uintptr_t)s_req.seq)) {
    return false;
  }
  if (xSemaphoreTake(s_done, pdMS_TO_TICKS(TRANSFER_MS)) != pdTRUE) {
    s_req.seq++;
    s_present = false; /* its DMA may still write into the buffer: no more until it is plugged in again */
    s_state = USB_FLASH_UNREADABLE;
    ESP_LOGE(TAG, "the drive doesn't answer (block %lu)", (unsigned long)lba);
    return false;
  }
  return s_req.ok;
}

/* ---- the FatFs disk ------------------------------------------------------ */

static DSTATUS disk_state(void) {
  if (!s_present || !s_init) {
    return STA_NOINIT;
  }
  return FLASH_WRITABLE ? 0 : STA_PROTECT;
}

static DSTATUS flash_status(BYTE pdrv) {
  (void)pdrv;
  return disk_state();
}

/* FatFs would mount by itself at any access to a disk that isn't
 * initialized, and leak a sector buffer each time: only the mounter may. */
static DSTATUS flash_init(BYTE pdrv) {
  (void)pdrv;
  if (s_present && s_may_init) {
    s_init = true;
  }
  return disk_state();
}

static DRESULT blocks(bool write, BYTE *buf, uint32_t lba, UINT count) {
  DRESULT ret = RES_OK;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  uint32_t plug = s_plug;
  while (count && ret == RES_OK) {
    if (!s_present || !s_init || plug != s_plug) {
      ret = RES_NOTRDY;
      break;
    }
    UINT n = BUF_SIZE / s_block;
    if (n > count) {
      n = count;
    }
    if (lba >= s_blocks || n > s_blocks - lba) {
      ret = RES_PARERR;
      break;
    }
    if (write) {
      memcpy(s_buf, buf, (size_t)n * s_block);
    }
    if (!transfer(write, lba, (uint16_t)n)) {
      ret = RES_ERROR;
      break;
    }
    if (!write) {
      memcpy(buf, s_buf, (size_t)n * s_block);
    }
    buf += (size_t)n * s_block;
    lba += n;
    count -= n;
  }
  xSemaphoreGive(s_lock);
  return ret;
}

static DRESULT flash_read(BYTE pdrv, BYTE *buf, uint32_t lba, UINT count) {
  (void)pdrv;
  return blocks(false, buf, lba, count);
}

static DRESULT flash_write(BYTE pdrv, const BYTE *buf, uint32_t lba, UINT count) {
  (void)pdrv;
  return FLASH_WRITABLE ? blocks(true, (BYTE *)(uintptr_t)buf, lba, count) : RES_WRPRT;
}

static DRESULT flash_ioctl(BYTE pdrv, BYTE cmd, void *arg) {
  (void)pdrv;
  if (disk_state() & STA_NOINIT) {
    return RES_NOTRDY;
  }
  switch (cmd) {
  case CTRL_SYNC:
    return RES_OK; /* every write is waited for */
  case GET_SECTOR_COUNT:
    *(DWORD *)arg = s_blocks;
    return RES_OK;
  case GET_SECTOR_SIZE:
    *(WORD *)arg = (WORD)s_block;
    return RES_OK;
  case GET_BLOCK_SIZE:
    *(DWORD *)arg = 1; /* erase block: unknown */
    return RES_OK;
  default:
    return RES_PARERR;
  }
}

bool usb_flash_is_hidden(const char *path) {
  size_t root = strlen(USB_FLASH_MOUNT_POINT);
  if (s_state != USB_FLASH_MOUNTED || strncmp(path, USB_FLASH_MOUNT_POINT, root) != 0) {
    return false;
  }
  char fat_path[FF_MAX_LFN + 16];
  snprintf(fat_path, sizeof(fat_path), "%s%s", s_drive, path[root] ? path + root : "/");
  FILINFO info;
  return f_stat(fat_path, &info) == FR_OK && (info.fattrib & (AM_HID | AM_SYS)) != 0;
}

/* ---- mounting ------------------------------------------------------------ */

static bool register_once(void) {
  if (s_fs) {
    return true;
  }
  static const ff_diskio_impl_t disk = {
    .init = flash_init,
    .status = flash_status,
    .read = flash_read,
    .write = flash_write,
    .ioctl = flash_ioctl,
  };
  esp_err_t err = ff_diskio_get_drive(&s_pdrv);
  if (err == ESP_OK) {
    ff_diskio_register(s_pdrv, &disk);
    snprintf(s_drive, sizeof(s_drive), "%u:", (unsigned)(s_pdrv % 10));
    const esp_vfs_fat_conf_t conf = {
      .base_path = USB_FLASH_MOUNT_POINT,
      .fat_drive = s_drive,
      .max_files = MAX_FILES,
    };
    err = esp_vfs_fat_register(&conf, &s_fs);
    if (err != ESP_OK) {
      s_fs = NULL;
      ff_diskio_unregister(s_pdrv);
    }
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "cannot register %s: %s", USB_FLASH_MOUNT_POINT, esp_err_to_name(err));
  }
  return err == ESP_OK;
}

static void mount(void) {
  uint32_t plug = s_plug;
  FRESULT res = FR_INT_ERR;
  if (register_once()) {
    /* The drive before. An access after it was pulled out leaves FatFs's
     * sector buffer behind, marked as not mounted: f_mount() wouldn't free it. */
    void *left = s_fs->fs_type == 0 ? s_fs->win : NULL;
    f_mount(NULL, s_drive, 0);
    s_fs->win = NULL;
    if (left) {
      ff_memfree(left);
    }
    s_init = false;
    s_may_init = true;
    res = f_mount(s_fs, s_drive, 1);
    s_may_init = false;
    if (res != FR_OK) {
      s_init = false;
      if (s_fs->win) { /* FatFs forgets it when a mount fails */
        ff_memfree(s_fs->win);
        s_fs->win = NULL;
      }
    }
  }
  if (plug != s_plug || !s_present) {
    return; /* gone meanwhile, or another one: umount_cb or the next round says */
  }
  s_state = res == FR_OK ? USB_FLASH_MOUNTED : USB_FLASH_UNREADABLE;
  if (res == FR_OK) {
    ESP_LOGI(TAG, "mounted at %s", USB_FLASH_MOUNT_POINT);
  } else {
    ESP_LOGW(TAG, "not mounted: FatFs error %d%s", res, res == FR_NO_FILESYSTEM ? " (no FAT file system)" : "");
  }
}

static void mounter(void *arg) {
  (void)arg;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (s_present) {
      mount();
    }
  }
}

/* What the first drive needs, kept from then on. */
static bool prepare(void) {
  if (!s_lock) {
    s_lock = xSemaphoreCreateMutex();
  }
  if (!s_done) {
    s_done = xSemaphoreCreateBinary();
  }
  if (!s_buf) {
    s_buf = heap_caps_malloc(BUF_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  }
  if (s_lock && s_done && s_buf && !s_mounter) {
    xTaskCreatePinnedToCoreWithCaps(mounter, "usbflash", MOUNT_STACK, NULL, 3, &s_mounter, 0,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  return s_lock && s_done && s_buf && s_mounter;
}

/* ---- TinyUSB's callbacks (its task) --------------------------------------- */

void tuh_msc_mount_cb(uint8_t dev_addr) {
  s_addr = dev_addr;
  s_block = tuh_msc_get_block_size(dev_addr, 0);
  s_blocks = tuh_msc_get_block_count(dev_addr, 0);
  ESP_LOGI(TAG, "%lu blocks of %lu bytes", (unsigned long)s_blocks, (unsigned long)s_block);
  s_plug++;
  s_init = false;
  if (s_block < 512 || s_block > 4096 || (s_block & (s_block - 1)) || !prepare()) {
    s_state = USB_FLASH_UNREADABLE;
    return;
  }
  s_state = USB_FLASH_MOUNTING;
  s_present = true;
  xTaskNotifyGive(s_mounter);
}

void tuh_msc_umount_cb(uint8_t dev_addr) {
  (void)dev_addr;
  s_present = false;
  s_init = false;
  s_state = USB_FLASH_NONE;
  if (s_done) {
    finish(false); /* who waits for a transfer hears that it failed */
  }
}

void usb_flash_detach(void) {
  s_present = false;
  s_init = false;
  s_state = USB_FLASH_NONE;
  if (s_lock) {
    xSemaphoreTake(s_lock, portMAX_DELAY); /* the transfer under way has ended */
    xSemaphoreGive(s_lock);
  }
}
