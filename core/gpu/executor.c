#include "gpu/executor.h"

#include <stdatomic.h>
#include <string.h>

#include "common/log.h"
#include "gpu/block_linear.h"
#include "gpu/completion.h"
#include "gpu/maxwell.h"

/* A GOB is 32 pieces of 16 bytes: the longest run of a row that is together
 * in memory. */
#define PIECE_BYTES 16u
/* Moved at a time. A multiple of every pixel size and of PIECE_BYTES. */
#define CHUNK_BYTES 1024u
#define UNORM8_MAX 255u

/* ------------------------------------------------------------------ */
/* Surfaces.                                                            */
/* ------------------------------------------------------------------ */

/* A surface over checked ranges: every one is guest RAM. */
typedef struct View {
  const Gpu_Surface *surface;
  const Gpu_Range *ranges;
  uint64_t size; /* of all ranges */
  /* The range used last, and where it starts in the surface's memory. */
  uint32_t current;
  uint64_t current_start;
} View;

static bool open_view(const Gpu_Surface *surface, const Gpu_Range *ranges,
                      uint32_t record_ranges, View *out) {
  if (surface->range_count == 0 || surface->range_count > GPU_COMMAND_MAX_RANGES ||
      surface->first_range > record_ranges ||
      surface->range_count > record_ranges - surface->first_range) {
    return false;
  }
  *out = (View){.surface = surface, .ranges = ranges + surface->first_range};
  for (uint32_t i = 0; i < surface->range_count; i++) {
    uint8_t *host = NULL;
    const Gpu_Range *range = &out->ranges[i];
    if (range->size == 0 ||
        vmm_layout_physical_to_host(range->guest_pa, range->size, &host).code != RESULT_OK) {
      return false;
    }
    out->size += range->size;
  }
  return true;
}

/* Whether a rectangle, which is not empty, lies in the surface's memory. */
static bool contains_rect(const View *view, const Gpu_Rect *rect) {
  const Gpu_Surface *s = view->surface;
  if (rect->width_bytes == 0 || rect->rows == 0) return false;
  if (s->layout == GPU_SURFACE_PITCH) {
    const int64_t first = (int64_t)s->row_zero + (int64_t)rect->y * s->pitch + rect->x_bytes;
    const int64_t last = first + (int64_t)(rect->rows - 1u) * s->pitch;
    const int64_t low = first < last ? first : last;
    const int64_t high = first < last ? last : first;
    return low >= 0 && high <= (int64_t)view->size &&
           rect->width_bytes <= (uint64_t)((int64_t)view->size - high);
  }
  if (s->layout != GPU_SURFACE_BLOCK_LINEAR || s->pitch <= 0) return false;
  const uint64_t needed = block_linear_size((uint32_t)s->pitch, s->rows, s->block_height_log2);
  return needed != 0 && needed <= view->size &&
         (uint64_t)rect->x_bytes + rect->width_bytes <= (uint32_t)s->pitch &&
         (uint64_t)rect->y + rect->rows <= s->rows;
}

/* Rows that overlap would let a small record write without end. */
static bool rows_are_apart(const View *view, const Gpu_Rect *rect) {
  const int64_t pitch = view->surface->pitch;
  return view->surface->layout == GPU_SURFACE_BLOCK_LINEAR || rect->rows == 1 ||
         (pitch < 0 ? -pitch : pitch) >= (int64_t)rect->width_bytes;
}

/* The host memory at `offset` of the surface's memory, and in *out_size how
 * much of the `wanted` bytes is together there. */
static uint8_t *memory_at(View *view, uint64_t offset, uint32_t wanted, uint32_t *out_size) {
  while (offset < view->current_start) {
    view->current--;
    view->current_start -= view->ranges[view->current].size;
  }
  while (offset - view->current_start >= view->ranges[view->current].size) {
    view->current_start += view->ranges[view->current].size;
    view->current++;
  }
  const Gpu_Range *range = &view->ranges[view->current];
  const uint64_t into = offset - view->current_start;
  *out_size = range->size - into < wanted ? (uint32_t)(range->size - into) : wanted;
  uint8_t *host = NULL;
  (void)vmm_layout_physical_to_host(range->guest_pa + into, *out_size, &host);
  return host;
}

/* Where byte `x` of row `y` is, and in *out_size how much of the row is
 * together from there. */
static uint64_t offset_of(const Gpu_Surface *s, uint32_t x, uint32_t y, uint32_t wanted,
                          uint32_t *out_size) {
  if (s->layout == GPU_SURFACE_PITCH) {
    *out_size = wanted;
    return (uint64_t)((int64_t)s->row_zero + (int64_t)y * s->pitch + x);
  }
  const uint32_t in_piece = x % PIECE_BYTES;
  *out_size = wanted < PIECE_BYTES - in_piece ? wanted : PIECE_BYTES - in_piece;
  return block_linear_gob_offset((uint32_t)s->pitch, s->block_height_log2, x, y) +
         block_linear_offset_in_gob(x % BLOCK_LINEAR_GOB_WIDTH_BYTES, y % BLOCK_LINEAR_GOB_ROWS);
}

typedef enum Direction { READ_SURFACE, WRITE_SURFACE } Direction;

static void move_row(View *view, uint32_t x, uint32_t y, uint8_t *buffer, uint32_t bytes,
                     Direction direction) {
  while (bytes > 0) {
    uint32_t run = 0;
    const uint64_t offset = offset_of(view->surface, x, y, bytes, &run);
    uint32_t size = 0;
    uint8_t *memory = memory_at(view, offset, run, &size);
    if (direction == WRITE_SURFACE) {
      memcpy(memory, buffer, size);
    } else {
      memcpy(buffer, memory, size);
    }
    x += size;
    buffer += size;
    bytes -= size;
  }
}

/* ------------------------------------------------------------------ */
/* Clear values.                                                        */
/* ------------------------------------------------------------------ */

/* Entry n: the linear value whose sRGB encoding is (n + 0.5) / 255, so an
 * encoded byte is the number of entries at or below its linear value. */
static const double k_srgb_steps[UNORM8_MAX] = {
    0.00015176349177441876, 0.00045529047532325625, 0.00075881745887209371, 0.0010623444424209313, 0.0013658714259697686,
    0.0016693984095186062, 0.0019729253930674436, 0.0022764523766162811, 0.0025799793601651187, 0.0028835063437139563,
    0.003188300904430532, 0.0035092593495812301, 0.0038483149330964263, 0.0042057480301049468, 0.00458183274052838,
    0.0049768372502740233, 0.0053910241598063811, 0.005824650784040898, 0.0062779694269141078, 0.0067512276334986228,
    0.0072446684221289213, 0.0077585304986678601, 0.0082930484547623293, 0.0088484529516984975, 0.00942497089126609,
    0.010022825574869039, 0.010642236851973576, 0.011283421258858298, 0.011946592148522129, 0.012631959812511863,
    0.013339731595349034, 0.014070112002164469, 0.014823302800086416, 0.015599503113873273, 0.016398909516233677,
    0.017221716113234104, 0.018068114625156378, 0.018938294463134074, 0.019832442801866853, 0.02075074464868551,
    0.021693382909216234, 0.022660538449872064, 0.023652390157379497, 0.024669114995532006, 0.025710888059345766,
    0.026777882626779784, 0.027870270208169259, 0.028988220593509972, 0.030131901897720907, 0.031301480604002861,
    0.032497121605402225, 0.033718988244681086, 0.034967242352587947, 0.036242044284616387, 0.037543552956333111,
    0.038871925877351582, 0.040227319184021844, 0.041609887670902887, 0.043019784821079411, 0.044457162835380919,
    0.04592217266055746, 0.047414964016462821, 0.048935685422292978, 0.050484484221924877, 0.052061506608397201,
    0.053666897647573375, 0.055300801301023862, 0.056963360448162942, 0.058654716907673543, 0.060375011458250812,
    0.062124383858694746, 0.06390297286737924, 0.065710916261124602, 0.067548350853498043, 0.06941541251256611,
    0.071312236178121435, 0.073238955878405426, 0.075195704746346667, 0.077182615035334343, 0.079199818134545033,
    0.081247444583840409, 0.083325624088251643, 0.085434485532067034, 0.087574156992536831, 0.089744765753210623,
    0.091946438316919774, 0.094179300418418391, 0.096443477036695036, 0.098739092406966933, 0.1010662700323678,
    0.10342513269534023, 0.1058158024687427, 0.10823840072668099, 0.11069304815507364, 0.11317986476196008,
    0.11569896988756009, 0.11825048221409341, 0.12083451977536606, 0.12345119996613248, 0.12610063955123937,
    0.12878295467455941, 0.13149826086772048, 0.13424667305863719, 0.13702830557985107, 0.13984327217668513,
    0.14269168601521828, 0.14557365969008559, 0.14848930523210871, 0.15143873411576272, 0.1544220572664832,
    0.1574393850678189, 0.1604908273684337, 0.16357649348896341, 0.1666964922287304, 0.16985093187232053,
    0.17303992019602688, 0.1762635644741625, 0.17952197148524762, 0.18281524751807332, 0.18614349837764563,
    0.18950682939101379, 0.19290534541298454, 0.19633915083172693, 0.19980834957426891, 0.20331304511189069,
    0.20685334046541501, 0.21042933821039977, 0.21404114048223255, 0.21768884898113222, 0.22137256497705879,
    0.22509238931453279, 0.22884842241736916, 0.23264076429332461, 0.23646951453866302, 0.24033477234264017,
    0.2442366364919083, 0.24817520537484558, 0.25215057698580889, 0.25616284892931379, 0.26021211842414343,
    0.26429848230738662, 0.26842203703840828, 0.27258287870275355, 0.27678110301598524, 0.28101680532745971,
    0.28529008062403893, 0.28960102353374223, 0.29394972832933958, 0.29833628893188452, 0.30276079891419333,
    0.30722335150426627, 0.31172403958865513, 0.3162629557157785, 0.32084019209918369, 0.32545584062075916,
    0.33010999283389664, 0.33480273996660304, 0.33953417292456833, 0.34430438229418264, 0.34911345834551089,
    0.35396149103522073, 0.35884857000946707, 0.3637747846067349, 0.36874022386063821, 0.37374497650267891,
    0.37878913096496591, 0.38387277538289261, 0.38899599759777848, 0.39415888515946967, 0.3993615253289054,
    0.40460400508064542, 0.40988641110536289, 0.41520882981230195, 0.42057134733170159, 0.42597404951718398,
    0.43141702194811221, 0.43690034993191296, 0.4424241185063697, 0.44798841244188325, 0.45359331624370169,
    0.45923891415412094, 0.46492529015465522, 0.47065252796817919, 0.47642071106104089, 0.4822299226451468,
    0.48808024568002051, 0.49397176287483296, 0.49990455669040795, 0.50587870934119983, 0.51189430279724724,
    0.5179514187861014, 0.52405013879472884, 0.53019054407139199, 0.53637271562750366, 0.54259673423945975,
    0.54886268045044928, 0.55517063457223936, 0.56152067668694239, 0.56791288664875739, 0.57434734408569166,
    0.58082412840126207, 0.58734331877617363, 0.59390499416998066, 0.6005092333227251, 0.60715611475655584,
    0.61384571677733113, 0.62057811747619895, 0.62735339473115903, 0.63417162620860912, 0.64103288936486924,
    0.64793726144769204, 0.6548848194977529, 0.66187564035012247, 0.66890980063572592, 0.67598737678278087,
    0.68310844501822221, 0.69027308136910925, 0.69748136166401642, 0.70473336153441068, 0.71202915641601039,
    0.71936882155013127, 0.72675243198501716, 0.73418006257715418, 0.74165178799257336, 0.74916768270813605,
    0.75672782101280722, 0.7643322770089146, 0.77198112461339308, 0.77967443755901666, 0.78741228939561736,
    0.79519475349129032, 0.80302190303358689, 0.81089381103069336, 0.81881055031259986, 0.82677219353225406,
    0.83477881316670599, 0.84283048151823714, 0.8509272707154808, 0.85906925271453016, 0.86725649930003423,
    0.87548908208628184, 0.88376707251827691, 0.89209054187280101, 0.90045956125946547, 0.90887420162175181,
    0.91733453373804386, 0.92584062822264912, 0.93439255552680667, 0.9429903859396902, 0.95163418958939683,
    0.96032403644392739, 0.969059996312159, 0.97784213884480442, 0.98667053353536605, 0.99554524972107761,
};

/* A register's float bits in [0, 1]; NaN is 0. */
static double unit_value(uint32_t bits) {
  float value;
  memcpy(&value, &bits, sizeof value);
  if (!(value > 0.0f)) return 0.0;
  return value < 1.0f ? (double)value : 1.0;
}

static uint32_t to_unorm(uint32_t bits, uint32_t max) {
  return (uint32_t)(unit_value(bits) * max + 0.5);
}

static uint32_t to_srgb(uint32_t bits) {
  const double value = unit_value(bits);
  uint32_t low = 0;
  uint32_t high = UNORM8_MAX;
  while (low < high) {
    const uint32_t middle = (low + high) / 2u;
    if (k_srgb_steps[middle] <= value) {
      low = middle + 1u;
    } else {
      high = middle;
    }
  }
  return low;
}

static Gpu_Clear_Pixel pack_565(const uint32_t value[4], uint32_t channels) {
  const uint32_t pixel =
      to_unorm(value[0], 31) << 11 | to_unorm(value[1], 63) << 5 | to_unorm(value[2], 31);
  const uint32_t mask = (channels & GPU_CLEAR_RED ? 31u << 11 : 0u) |
                        (channels & GPU_CLEAR_GREEN ? 63u << 5 : 0u) |
                        (channels & GPU_CLEAR_BLUE ? 31u : 0u);
  return (Gpu_Clear_Pixel){.size = 2,
                           .bytes = {(uint8_t)pixel, (uint8_t)(pixel >> 8)},
                           .mask = {(uint8_t)mask, (uint8_t)(mask >> 8)}};
}

/* Four bytes: red first or blue first in memory, then alpha, or nothing. */
static Gpu_Clear_Pixel pack_8888(const uint32_t value[4], uint32_t channels, bool blue_first,
                                 bool srgb, bool has_alpha) {
  Gpu_Clear_Pixel pixel = {.size = 4};
  for (uint32_t i = 0; i < 4; i++) {
    const uint32_t byte = blue_first && i < 3 ? 2u - i : i;
    const bool present = i < 3 || has_alpha;
    if (!present || !(channels & 1u << i)) continue;
    pixel.bytes[byte] =
        (uint8_t)(srgb && i < 3 ? to_srgb(value[i]) : to_unorm(value[i], UNORM8_MAX));
    pixel.mask[byte] = 0xFF;
  }
  return pixel;
}

bool gpu_clear_pixel(uint32_t format, const uint32_t value[4], uint32_t channels,
                     Gpu_Clear_Pixel *out) {
  switch (format) {
    case MAXWELL_COLOR_A8R8G8B8: *out = pack_8888(value, channels, true, false, true); return true;
    case MAXWELL_COLOR_A8RL8GL8BL8: *out = pack_8888(value, channels, true, true, true); return true;
    case MAXWELL_COLOR_A8B8G8R8: *out = pack_8888(value, channels, false, false, true); return true;
    case MAXWELL_COLOR_A8BL8GL8RL8:
      *out = pack_8888(value, channels, false, true, true);
      return true;
    case MAXWELL_COLOR_X8R8G8B8: *out = pack_8888(value, channels, true, false, false); return true;
    case MAXWELL_COLOR_X8RL8GL8BL8:
      *out = pack_8888(value, channels, true, true, false);
      return true;
    case MAXWELL_COLOR_X8B8G8R8: *out = pack_8888(value, channels, false, false, false); return true;
    case MAXWELL_COLOR_X8BL8GL8RL8:
      *out = pack_8888(value, channels, false, true, false);
      return true;
    case MAXWELL_COLOR_R5G6B5: *out = pack_565(value, channels); return true;
    default: return false;
  }
}

/* ------------------------------------------------------------------ */
/* Records. False: the record makes no sense, and nothing was written.  */
/* ------------------------------------------------------------------ */

/* The record as its struct, and what follows it; NULL if it is too short. */
static const void *payload_of(const Gpu_Command_Header *header, size_t record_bytes,
                              uint64_t *out_bytes) {
  if (header->size < record_bytes) return NULL;
  *out_bytes = header->size - record_bytes;
  return (const uint8_t *)header + record_bytes;
}

static bool run_semaphore(const Gpu_Command_Header *header) {
  if (header->size < sizeof(Gpu_Command_Semaphore)) return false;
  const Gpu_Command_Semaphore *record = (const void *)header;
  struct {
    uint32_t payload, zero;
    uint64_t timestamp;
  } value = {record->payload, 0, record->timestamp};
  const uint64_t bytes = record->with_timestamp ? sizeof value : sizeof value.payload;
  uint8_t *host = NULL;
  if (vmm_layout_physical_to_host(record->guest_pa, bytes, &host).code != RESULT_OK) return false;
  /* A thread that sees the value must see what was written before it. */
  atomic_thread_fence(memory_order_release);
  memcpy(host, &value, bytes);
  return true;
}

static bool run_write(const Gpu_Command_Header *header) {
  uint64_t bytes = 0;
  const Gpu_Command_Write *record = (const void *)header;
  const Gpu_Range *ranges = payload_of(header, sizeof *record, &bytes);
  if (!ranges) return false;
  const uint64_t data_bytes = (uint64_t)record->rect.width_bytes * record->rect.rows;
  const uint64_t range_bytes = (uint64_t)record->destination.range_count * sizeof(Gpu_Range);
  if (data_bytes > GPU_COMMAND_MAX_INLINE_BYTES || range_bytes > bytes ||
      data_bytes > bytes - range_bytes) {
    return false;
  }
  View view;
  if (!open_view(&record->destination, ranges, record->destination.range_count, &view) ||
      !contains_rect(&view, &record->rect)) {
    return false;
  }
  uint8_t data[GPU_COMMAND_MAX_INLINE_BYTES];
  memcpy(data, (const uint8_t *)ranges + range_bytes, data_bytes);
  for (uint32_t row = 0; row < record->rect.rows; row++) {
    move_row(&view, record->rect.x_bytes, record->rect.y + row,
             data + (size_t)row * record->rect.width_bytes, record->rect.width_bytes,
             WRITE_SURFACE);
  }
  return true;
}

static bool run_copy(const Gpu_Command_Header *header) {
  uint64_t bytes = 0;
  const Gpu_Command_Copy *record = (const void *)header;
  const Gpu_Range *ranges = payload_of(header, sizeof *record, &bytes);
  if (!ranges) return false;
  const uint32_t range_count = (uint32_t)(bytes / sizeof(Gpu_Range));
  const Gpu_Rect *to = &record->destination_rect;
  const Gpu_Rect from = {record->source_x_bytes, record->source_y, to->width_bytes, to->rows};
  View source, destination;
  if (!open_view(&record->source, ranges, range_count, &source) ||
      !open_view(&record->destination, ranges, range_count, &destination) ||
      !contains_rect(&source, &from) || !contains_rect(&destination, to) ||
      !rows_are_apart(&destination, to)) {
    return false;
  }
  uint8_t chunk[CHUNK_BYTES];
  for (uint32_t row = 0; row < to->rows; row++) {
    for (uint32_t done = 0; done < to->width_bytes;) {
      const uint32_t left = to->width_bytes - done;
      const uint32_t size = left < sizeof chunk ? left : (uint32_t)sizeof chunk;
      move_row(&source, from.x_bytes + done, from.y + row, chunk, size, READ_SURFACE);
      move_row(&destination, to->x_bytes + done, to->y + row, chunk, size, WRITE_SURFACE);
      done += size;
    }
  }
  return true;
}

static bool is_full_mask(const Gpu_Clear_Pixel *pixel) {
  for (uint32_t i = 0; i < pixel->size; i++) {
    if (pixel->mask[i] != 0xFF) return false;
  }
  return true;
}

static bool run_clear(const Gpu_Command_Header *header) {
  uint64_t bytes = 0;
  const Gpu_Command_Clear_Color *record = (const void *)header;
  const Gpu_Range *ranges = payload_of(header, sizeof *record, &bytes);
  Gpu_Clear_Pixel pixel;
  if (!ranges || !gpu_clear_pixel(record->format, record->value, record->channels, &pixel)) {
    return false;
  }
  const uint64_t x = (uint64_t)record->x * pixel.size;
  const uint64_t width = (uint64_t)record->width * pixel.size;
  if (x > UINT32_MAX || width > UINT32_MAX) return false;
  const Gpu_Rect rect = {(uint32_t)x, record->y, (uint32_t)width, record->height};
  View view;
  if (!open_view(&record->target, ranges, (uint32_t)(bytes / sizeof(Gpu_Range)), &view) ||
      !contains_rect(&view, &rect) || !rows_are_apart(&view, &rect)) {
    return false;
  }
  uint8_t pattern[CHUNK_BYTES], mask[CHUNK_BYTES], chunk[CHUNK_BYTES];
  for (uint32_t i = 0; i < CHUNK_BYTES; i++) {
    mask[i] = pixel.mask[i % pixel.size];
    pattern[i] = pixel.bytes[i % pixel.size] & mask[i];
  }
  const bool full = is_full_mask(&pixel);
  for (uint32_t row = 0; row < rect.rows; row++) {
    for (uint32_t done = 0; done < rect.width_bytes;) {
      const uint32_t left = rect.width_bytes - done;
      const uint32_t size = left < CHUNK_BYTES ? left : CHUNK_BYTES;
      if (!full) {
        move_row(&view, rect.x_bytes + done, rect.y + row, chunk, size, READ_SURFACE);
        for (uint32_t i = 0; i < size; i++) {
          chunk[i] = (uint8_t)((chunk[i] & ~mask[i]) | pattern[i]);
        }
      }
      move_row(&view, rect.x_bytes + done, rect.y + row, full ? pattern : chunk, size,
               WRITE_SURFACE);
      done += size;
    }
  }
  return true;
}

uint32_t gpu_executor_run(uint32_t max_records) {
  uint32_t done_records = 0;
  while (done_records < max_records) {
    const Gpu_Command_Header *header = gpu_ring_peek();
    if (!header) break;
    bool valid = false;
    switch ((Gpu_Command_Type)header->type) {
      case GPU_COMMAND_SYNCPOINT: {
        const Gpu_Command_Syncpoint *record = (const void *)header;
        valid = header->size >= sizeof *record;
        if (!valid) break;
        const Completion_Record done = {.syncpoint_id = record->syncpoint_id,
                                        .value = record->value};
        if (!completion_push(done)) return done_records;
        break;
      }
      case GPU_COMMAND_SEMAPHORE: valid = run_semaphore(header); break;
      case GPU_COMMAND_WRITE: valid = run_write(header); break;
      case GPU_COMMAND_COPY: valid = run_copy(header); break;
      case GPU_COMMAND_CLEAR_COLOR: valid = run_clear(header); break;
      case GPU_COMMAND_PAD: /* gpu_ring_peek skips it */
      default: break;
    }
    if (!valid) log_warn("[gpu] record of type %u, %u bytes, skipped", header->type, header->size);
    gpu_ring_consume();
    done_records++;
  }
  return done_records;
}
