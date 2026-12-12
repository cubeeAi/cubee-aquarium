#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"

// 只读映射在 SPIFFS 挂载前建立，寿命与本次启动一致。文件查页、锁、写入和回收仍由 SPIFFS 管理。
static const esp_partition_t *atlas_partition;
static const unsigned char *atlas_bytes;
static esp_partition_mmap_handle_t atlas_handle;
void reefMapVolume(void) {
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "spiffs");
    const void *base = NULL;
    esp_err_t status = part && !part->encrypted ?
        esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &base, &atlas_handle) : ESP_ERR_NOT_SUPPORTED;
    if (status == ESP_OK) { atlas_bytes = base; atlas_partition = part; }
    ESP_LOGI("reef_storage", "resource partition read cache=%s", esp_err_to_name(status));
}

// 仅用于 ESP-IDF SPIFFS 适配器的分区读入口。正常 flash 写入/擦除由 IDF 负责失效已映射缓存。
esp_err_t reef_spiffs_read(const esp_partition_t *part, size_t off, void *dst, size_t size) {
    if (!atlas_bytes || part != atlas_partition) return esp_partition_read(part, off, dst, size);
    if (off > part->size || size > part->size - off) return ESP_ERR_INVALID_SIZE;
    if (size) memcpy(dst, atlas_bytes + off, size);
    return ESP_OK;
}

#include "esp_rom_crc.h"
#include "spiffs_api.h"
#include "spiffs_nucleus.h"

// SPIFFS 维护文件页索引，回收搬移时也更新该索引。读取和搬移使用同一把卷锁。
static spiffs *atlas_fs;
typedef struct { spiffs_ix_map ix; size_t size,payload; spiffs_file fd; spiffs_page_ix entries[]; } FilePages;

s32_t __real_SPIFFS_mount(spiffs *, spiffs_config *, u8_t *, u8_t *, u32_t, void *, u32_t, spiffs_check_callback);
s32_t __wrap_SPIFFS_mount(spiffs *fs, spiffs_config *cfg, u8_t *work, u8_t *fds, u32_t nfds,
                         void *cache, u32_t nc, spiffs_check_callback cb) {
    s32_t rc=__real_SPIFFS_mount(fs,cfg,work,fds,nfds,cache,nc,cb);
    if (rc==SPIFFS_OK && atlas_partition && ((esp_spiffs_t *)fs->user_data)->partition==atlas_partition)
        atlas_fs=fs;
    return rc;
}

// 每个打开的文件拥有独立页表。文件系统垃圾回收在同一把卷锁下更新物理页。
bool reefReadPages(void *handle,size_t offset,void *out,size_t size) {
    FilePages *file=handle;
    if(!file || offset>file->size || size>file->size-offset)return false;
    uint8_t *dst=out; bool ok=true;
    SPIFFS_LOCK(atlas_fs);
    while(size){
        size_t within=offset%file->payload;
        spiffs_page_ix pix=file->entries[offset/file->payload];
        size_t address=SPIFFS_PAGE_TO_PADDR(atlas_fs,pix)+sizeof(spiffs_page_header)+within;
        size_t n=size<file->payload-within?size:file->payload-within;
        if(!pix||address>atlas_partition->size||n>atlas_partition->size-address){ok=false;break;}
        memcpy(dst,atlas_bytes+address,n);dst+=n;size-=n;offset+=n;
    }
    SPIFFS_UNLOCK(atlas_fs);
    return ok;
}
void *reefOpenPages(const char *name,size_t bytes) {
    if(!atlas_fs||!bytes||bytes>atlas_partition->size)return NULL;
    int count=SPIFFS_bytes_to_ix_map_entries(atlas_fs,bytes);
    if(count<=0)return NULL;
    FilePages *file=calloc(1,sizeof(*file)+count*sizeof(spiffs_page_ix));
    if(!file)return NULL;
    file->fd=SPIFFS_open(atlas_fs,name,SPIFFS_RDONLY,0);
    if(file->fd>=0&&SPIFFS_ix_map(atlas_fs,file->fd,&file->ix,0,bytes,file->entries)==SPIFFS_OK){
        file->size=bytes;file->payload=SPIFFS_DATA_PAGE_SIZE(atlas_fs);return file;
    }
    if(file->fd>=0)SPIFFS_close(atlas_fs,file->fd);
    free(file);return NULL;
}
void reefClosePages(void *handle){
    FilePages *file=handle;
    if(file){SPIFFS_close(atlas_fs,file->fd);free(file);}
}

// SPIFFS_info 的剩余量包含尚未擦除的已删除页。下载前在任务上下文分次回收，
// max_free_pages 为零时只处理整块都是已删除页的块，不动活跃数据或空白块。
void reefReclaimDeletedBlocks(void) {
    if (!atlas_fs) return;
    for (uint32_t i = 0; i < atlas_fs->block_count; ++i) {
        const s32_t status = SPIFFS_gc_quick(atlas_fs, 0);
        if (status == SPIFFS_ERR_NO_DELETED_BLOCKS) break;
        if (status != SPIFFS_OK) {
            ESP_LOGW("reef_storage", "cache reclaim failed status=%d", (int)status);
            break;
        }
    }

    // 空间统计包含散落在有效文件之间的已删页。首份副本写入前需留出数据页和索引的
    // 工作空间。SPIFFS_gc 在卷锁内更新活跃页表，仅在可直接分配的页不足时整理混合块。
    // 按 16 个块限制目标，每轮最多处理 CONFIG_SPIFFS_GC_MAX_RUNS 个块，无进展即停止。
    const uint32_t per_block = SPIFFS_PAGES_PER_BLOCK(atlas_fs) - SPIFFS_OBJ_LOOKUP_PAGES(atlas_fs);
    const uint32_t usable = (atlas_fs->block_count - 2) * per_block;
    int32_t previous = -1;
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        SPIFFS_LOCK(atlas_fs);
        const int32_t available = (int32_t)usable - (int32_t)atlas_fs->stats_p_allocated;
        const int32_t deleted = atlas_fs->stats_p_deleted;
        const int32_t blocks = atlas_fs->free_blocks;
        SPIFFS_UNLOCK(atlas_fs);
        const int32_t ready = available - deleted;
        const int32_t goal = available < (int32_t)(16 * per_block) ? available : (int32_t)(16 * per_block);
        ESP_LOGI("reef_storage", "cache free_blocks=%d ready_pages=%d deleted_pages=%d",
                 (int)blocks, (int)ready, (int)deleted);
        if (!deleted || goal <= 0 || (ready >= goal && blocks > 3) || (attempt && ready <= previous)) break;
        previous = ready;
        const s32_t status = SPIFFS_gc(atlas_fs, goal * SPIFFS_DATA_PAGE_SIZE(atlas_fs));
        if (status == SPIFFS_OK) break;
        if (status != SPIFFS_ERR_FULL) {
            ESP_LOGW("reef_storage", "cache compact failed status=%d", (int)status);
            break;
        }
    }
}
