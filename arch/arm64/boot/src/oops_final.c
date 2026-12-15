/* PUBLIC EXPORT: zero GPT identity; writer disabled unless privately configured. */
/* Optional terminal log in the dedicated POCO oops partition, NEVER logdump.
 * Enabled only by a separately qualified build AND loader_oops_final=1.
 * The first six MiB remain the kernel's native snapshot/panic slots. */
#define OOPS_FINAL_OFFSET (6ULL << 20)
#define OOPS_FINAL_ROOM   (2ULL << 20)
#define OOPS_FINAL_HEADER 64u
static int oops_final_requested, oops_final_candidates;
static uint64_t oops_final_token, oops_final_base;
static efi_block_io *oops_final_bio;
static uint8_t oops_final_buffer[OOPS_FINAL_ROOM] __attribute__((aligned(8192)));

/* Retain nothing from a kernel-supplied partition table. Read the first raw
 * unit's exact known GPT with both CRCs before entry; no block service needed. */
static void oops_final_prepare(void);

static void __attribute__((unused))
oops_final_offer(const efi_partition_info *p, efi_block_io *bio, uint64_t unit, int raw)
{
#if defined(HAKIOS_LOADER_OOPS_FINAL) && defined(HAKIOS_OOPS_DEVICE_CONFIGURED)
 static const char16 name[] = { 'o', 'o', 'p', 's', 0 };
 static const efi_guid type = { 0xc549751f, 0x0a51, 0x4334, {0xa8,0x5e,0x7d,0x3f,0x4f,0xdb,0x31,0x27} };
 static const efi_guid unique = {0};
 if (!oops_final_requested || memcmp(p->name, name, sizeof(name)) != 0) return;
 /* A duplicate candidate is ambiguous, even if one entry looks right. */
 if (++oops_final_candidates != 1) { oops_final_bio = NULL; return; }
 if (!str_eq(PLAT->name, "beryllium") || unit != 0 || p->type != 2 ||
     memcmp(&p->type_guid, &type, sizeof(type)) || memcmp(&p->unique_guid, &unique, sizeof(unique)) ||
     p->start_lba != 4096 || p->end_lba != 8191 || p->attributes != 0 ||
     bio == NULL || bio->media == NULL || !bio->media->present || bio->media->read_only ||
     bio->media->block_size != 4096 || bio->media->io_align > 8192 ||
     bio->read_blocks == NULL || bio->write_blocks == NULL || bio->flush_blocks == NULL ||
     (raw ? (bio->media->logical || bio->media->last_block < p->end_lba) :
            (!bio->media->logical || bio->media->last_block != 4095))) return;
 oops_final_base = raw ? p->start_lba : 0;
 oops_final_bio = bio;
#else
 (void)p; (void)bio; (void)unit; (void)raw;
#endif
}

static void
oops_final_prepare(void)
{
#if defined(HAKIOS_LOADER_OOPS_FINAL) && defined(HAKIOS_OOPS_DEVICE_CONFIGURED)
 static const efi_guid guid = EFI_BLOCK_IO_GUID;
 static const efi_guid disk = {0};
 efi_handle *handles;
 uint64_t count;
 static uint8_t header[4096];
 if (!oops_final_requested || !str_eq(PLAT->name, "beryllium") || !hc_known ||
     !hc_list_is_uefis() || hc_rd(HC_UTRLDBR) != 0 ||
     EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &guid, NULL, &count, &handles))) return;
 for (uint64_t i = 0; i < count; i++) {
  efi_block_io *bio;
  if (EFI_ERROR(BS->handle_protocol(handles[i], &guid, (void **)&bio)) ||
      bio == NULL || bio->media == NULL || bio->media->logical) continue;
  /* The first whole unit only: never substitute another disk after mismatch. */
  if (bio->media->block_size != 4096 || bio->media->last_block != 30038015 ||
      bio->media->io_align > 8192 || !bio->media->present || bio->read_blocks == NULL ||
      EFI_ERROR(bio->read_blocks(bio, bio->media->media_id, 1, 4096, oops_final_buffer))) break;
  memcpy(header, oops_final_buffer, sizeof(header));
  uint32_t size, crc, entries_crc, entries, entry_size;
  uint64_t here, table;
  memcpy(&size, header+12,4); memcpy(&crc,header+16,4); memcpy(&here,header+24,8);
  memcpy(&table,header+72,8); memcpy(&entries,header+80,4);
  memcpy(&entry_size,header+84,4); memcpy(&entries_crc,header+88,4);
  memset(header+16,0,4);
  if (memcmp(header,"EFI PART",8) || size != 92 || here != 1 || table != 2 ||
      entries != 32 || entry_size != 128 || memcmp(header+56,&disk,sizeof(disk)) ||
      ufs_crc32(header,size) != crc ||
      EFI_ERROR(bio->read_blocks(bio,bio->media->media_id,2,4096,oops_final_buffer)) ||
      ufs_crc32(oops_final_buffer,4096) != entries_crc) break;
  for (unsigned n=0;n<32;n++) {
   const uint8_t *e=oops_final_buffer+n*128;
   efi_partition_info p;
   memset(&p,0,sizeof(p)); p.type=2;
   memcpy(&p.type_guid,e,16); memcpy(&p.unique_guid,e+16,16);
   memcpy(&p.start_lba,e+32,8); memcpy(&p.end_lba,e+40,8);
   memcpy(&p.attributes,e+48,8); memcpy(p.name,e+56,72);
   oops_final_offer(&p,bio,0,1);
  }
  break;
 }
 BS->free_pool(handles);
#endif
}

/* Called only after run_kernel has regained firmware control. No kernel-side
 * UFS access is reopened and no write occurs unless firmware owns the list. */
static void
oops_final_save(uint64_t reason, uint64_t code)
{
 efi_block_io *bio = oops_final_bio;
 uint64_t len = staged_len, first = oops_final_base + OOPS_FINAL_OFFSET / 4096;
 uint64_t bytes;
 if (!oops_final_requested || oops_final_candidates != 1 || bio == NULL ||
     !hc_known || !hc_list_is_uefis() || hc_rd(HC_UTRLDBR) != 0 ||
     len == 0 || len > OOPS_FINAL_ROOM - OOPS_FINAL_HEADER ||
     first > bio->media->last_block || OOPS_FINAL_ROOM / 4096 > bio->media->last_block + 1 - first) return;
 bytes = (OOPS_FINAL_HEADER + len + 4095) & ~4095ULL;
 memset(oops_final_buffer, 0, bytes);
 memcpy(oops_final_buffer + OOPS_FINAL_HEADER, staged_data, len);
 /* Invalidate the old header first, then flush the complete new payload.
  * Only a successful payload flush permits publishing a valid header. */
 uint32_t id = bio->media->media_id;
 efi_status status = bio->write_blocks(bio, id, first, 4096, oops_final_buffer);
 if (!EFI_ERROR(status)) status = bio->flush_blocks(bio);
 if (!EFI_ERROR(status)) status = bio->write_blocks(bio, id, first, bytes, oops_final_buffer);
 if (!EFI_ERROR(status)) status = bio->flush_blocks(bio);
 if (EFI_ERROR(status)) { print("oops-final: payload NOT committed (%x)\n", status); return; }
 memcpy(oops_final_buffer, "HFIN0001", 8);
 uint64_t words[] = { len, ufs_fnv(0xcbf29ce484222325ULL, oops_final_buffer + OOPS_FINAL_HEADER, len),
     oops_final_token, reason, code, 0, 0 };
 memcpy(oops_final_buffer + 8, words, sizeof(words));
 status = bio->write_blocks(bio, id, first, 4096, oops_final_buffer);
 if (!EFI_ERROR(status)) status = bio->flush_blocks(bio);
 if (!EFI_ERROR(status)) status = bio->read_blocks(bio, id, first, bytes, block_buffer);
 int same = !EFI_ERROR(status) && memcmp(block_buffer, oops_final_buffer, bytes) == 0;
 print("oops-final: %d bytes in dedicated oops+6MiB, flushed/readback %s (%x)\n", len,
     same ? "verified" : "FAILED", status);
}
