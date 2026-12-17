HOST STUBS (not production) for audio_test.cpp: the FreeRTOS task-notification /
queue / spinlock surface, the legacy ESP-IDF 4.4 I2S driver (driver/i2s.h) and
the heap-capability queries used by src/core/sound_i2s.cpp and radio_audio.cpp.
Declarations only: audio_test.cpp implements them, either on a deterministic
virtual clock (manual mode) or with real threads (threads mode, run under TSan).
The I2S model follows the shipped libdriver.a (IDF 4.4.7) behaviour: a
continuously cycling DMA ring, a free-buffer queue of (count - 1) entries,
i2s_write() copying into curr_ptr/rw_pos and blocking per buffer, the EOF ISR
dropping the oldest free buffer when the queue is full and memsetting every
finished buffer when tx_desc_auto_clear is set, and i2s_zero_dma_buffer()
memsetting all buffers without the TX lock.
