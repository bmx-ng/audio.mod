#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "soloud_file.h"
#include "soloud_wavstream.h"
#include "brl.mod/blitz.mod/blitz.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

extern "C" {
SoLoud::File *bmx_soloud_streamfile_new(BBObject *handle);
int audio_soloud_file_TSoloudBufferedInput_StartWorker(BBBYTE *context);
BBObject *audio_soloud_file_TSoloudDecoderSession_Open(BBBYTE *cursor, BBINT *channels, BBINT *hertz, BBLONG *frames);
BBINT audio_soloud_file_TSoloudDecoderSession_Read(BBObject *session, BBFLOAT *destination, BBINT count);
BBINT audio_soloud_file_TSoloudDecoderSession_Seek(BBObject *session, BBLONG frame);
void audio_soloud_file_TSoloudDecoderSession_Close(BBObject *session);
}

namespace
{
using namespace SoLoud;

constexpr unsigned int bufferFrames = 16384;
constexpr unsigned int decodeFrames = 512;

struct StreamInput
{
    StreamInput(File *file, unsigned int length) : file(file), length(length) {}

    std::unique_ptr<File> file;
    const unsigned int length;
    std::mutex mutex;
};

// Each voice has its own cursor even when LoadSound was given one TStream.
// Only loaders and decoder workers access the underlying stream.
class StreamCursor : public File
{
public:
    explicit StreamCursor(const std::shared_ptr<StreamInput> &input) : input(input) {}

    int eof() override { return offset >= input->length; }
    unsigned int length() override { return input->length; }
    unsigned int pos() override { return offset; }

    void seek(int position) override
    {
        offset = position < 0 ? 0 : std::min(static_cast<unsigned int>(position), input->length);
    }

    unsigned int read(unsigned char *destination, unsigned int bytes) override
    {
        bytes = std::min(bytes, input->length - offset);
        if (!bytes)
            return 0;
        std::lock_guard<std::mutex> lock(input->mutex);
        if (input->file->pos() != offset)
        {
            input->file->seek(static_cast<int>(offset));
            if (input->file->pos() != offset)
                return 0;
        }
        unsigned int count = 0;
        while (count < bytes)
        {
            unsigned int read = input->file->read(destination + count, bytes - count);
            if (!read || read > bytes - count)
                break;
            count += read;
        }
        offset += count;
        return count;
    }

private:
    std::shared_ptr<StreamInput> input;
    unsigned int offset = 0;
};

class StreamDecoder
{
public:
    explicit StreamDecoder(StreamCursor &cursor)
        : session(audio_soloud_file_TSoloudDecoderSession_Open(
            reinterpret_cast<BBBYTE *>(&cursor), &channels, &hertz, &frames))
    {
        if (available())
        {
            BBRETAIN(session);
        }
    }

    StreamDecoder(const StreamDecoder &) = delete;
    StreamDecoder &operator=(const StreamDecoder &) = delete;

    ~StreamDecoder()
    {
        if (available())
        {
            audio_soloud_file_TSoloudDecoderSession_Close(session);
            BBRELEASE(session);
        }
    }

    bool available() const { return session && session != &bbNullObject; }

    int read(float *destination, unsigned int count)
    {
        return audio_soloud_file_TSoloudDecoderSession_Read(session, destination, count);
    }

    bool seek(unsigned int frame)
    {
        return audio_soloud_file_TSoloudDecoderSession_Seek(session, frame) != 0;
    }

    BBINT channels = 0;
    BBINT hertz = 0;
    BBLONG frames = -1;

private:
    BBObject *session;
};

struct StreamBuffer
{
    StreamBuffer(const WavStream &source, const std::shared_ptr<StreamInput> &input, BBLONG frames)
        : input(input), channels(source.mChannels), length(frames),
          sampleRate(source.mBaseSamplerate),
          samples(bufferFrames * channels), loopStarts(bufferFrames)
    {
        updateLoop(source.mFlags & AudioSource::SHOULD_LOOP, source.mLoopPoint);
    }

    std::shared_ptr<StreamInput> input;
    const unsigned int channels;
    const BBLONG length;
    const float sampleRate;
    std::vector<float> samples;
    std::vector<unsigned char> loopStarts;
    std::atomic<unsigned int> readOffset{0}, writeOffset{0};
    std::atomic<unsigned int> seekFrame{0}, seekRequest{0}, readyRequest{0};
    std::atomic<unsigned int> loopFrame{0};
    std::atomic<bool> looping{false}, ended{false}, failed{false}, cancelled{false};

    void updateLoop(bool enabled, double position)
    {
        double frame = position * sampleRate;
        unsigned int start = frame >= 0 && frame <= std::numeric_limits<unsigned int>::max() && (length < 0 || frame < length) ? static_cast<unsigned int>(frame) : 0;
        loopFrame.store(start, std::memory_order_relaxed);
        looping.store(enabled, std::memory_order_release);
    }

    void decode()
    {
        StreamCursor cursor(input);
        StreamDecoder decoder(cursor);
        if (!decoder.available() || decoder.channels != static_cast<int>(channels) ||
            decoder.hertz != sampleRate || decoder.frames != length)
        {
            failed.store(true, std::memory_order_release);
            return;
        }

        std::vector<float> scratch(decodeFrames * channels);
        unsigned int write = 0, generation = 0;
        bool atEnd = false, nextIsLoopStart = false;
        BBLONG nextFrame = 0;
        while (!cancelled.load(std::memory_order_acquire))
        {
            unsigned int requested = seekRequest.load(std::memory_order_acquire);
            if (requested != generation)
            {
                unsigned int frame = seekFrame.load(std::memory_order_relaxed);
                if (frame != length && !decoder.seek(frame))
                    break;
                readOffset.store(write, std::memory_order_relaxed);
                nextFrame = frame;
                atEnd = frame == length;
                nextIsLoopStart = false;
                ended.store(atEnd, std::memory_order_relaxed);
                generation = requested;
                readyRequest.store(generation, std::memory_order_release);
            }

            unsigned int used = write - readOffset.load(std::memory_order_acquire);
            if (used == bufferFrames || (atEnd && !looping.load(std::memory_order_acquire)))
            {
                bbDelay(2);
                continue;
            }
            if (atEnd)
            {
                unsigned int start = loopFrame.load(std::memory_order_relaxed);
                if (!decoder.seek(start))
                    break;
                nextFrame = start;
                nextIsLoopStart = true;
                atEnd = false;
                ended.store(false, std::memory_order_release);
            }

            unsigned int requestedFrames = std::min(decodeFrames, bufferFrames - used);
            int decoded = decoder.read(scratch.data(), requestedFrames);
            if (decoded < 0)
                break;
            unsigned int count = decoded;
            // A decoder that cannot produce a frame after rewinding must not
            // keep the mixer alive with an endless loop of silence.
            if (!count && (nextIsLoopStart || !write))
                break;
            for (unsigned int i = 0; i < count; ++i)
            {
                unsigned int slot = (write + i) % bufferFrames;
                loopStarts[slot] = nextIsLoopStart && i == 0;
                for (unsigned int channel = 0; channel < channels; ++channel)
                    samples[slot * channels + channel] = scratch[i * channels + channel];
            }
            if (count)
                nextIsLoopStart = false;
            write += count;
            writeOffset.store(write, std::memory_order_release);
            nextFrame += count;
            if (!count || nextFrame == length)
            {
                atEnd = true;
                ended.store(true, std::memory_order_release);
            }
        }
        failed.store(true, std::memory_order_release);
    }
};

class BufferedVoice : public AudioSourceInstance
{
public:
    explicit BufferedVoice(const std::shared_ptr<StreamBuffer> &buffer) : buffer(buffer) {}

    ~BufferedVoice() override
    {
        // SoLoud can delete a voice inside its mixer. The worker owns its
        // decoder and file until it observes cancellation.
        buffer->cancelled.store(true, std::memory_order_release);
    }

    bool hasEnded() override
    {
        if (stoppedAtLoop)
            return true;
        if (buffer->failed.load(std::memory_order_acquire))
        {
            mFlags &= ~LOOPING;
            return true;
        }
        return buffer->readyRequest.load(std::memory_order_acquire) == generation &&
               buffer->ended.load(std::memory_order_acquire) &&
               buffer->readOffset.load(std::memory_order_relaxed) ==
                   buffer->writeOffset.load(std::memory_order_acquire);
    }

    unsigned int getAudio(float *destination, unsigned int frames, unsigned int stride) override
    {
        bool loop = (mFlags & LOOPING) != 0;
        buffer->updateLoop(loop, mLoopPoint);
        unsigned int count = 0;
        if (buffer->readyRequest.load(std::memory_order_acquire) == generation)
        {
            unsigned int read = buffer->readOffset.load(std::memory_order_relaxed);
            unsigned int available = buffer->writeOffset.load(std::memory_order_acquire) - read;
            count = std::min(frames, available);
            for (unsigned int i = 0; i < count; ++i)
            {
                unsigned int slot = (read + i) % bufferFrames;
                if (buffer->loopStarts[slot])
                {
                    if (!loop)
                    {
                        stoppedAtLoop = true;
                        count = i;
                        break;
                    }
                    ++mLoopCount;
                    mStreamPosition = static_cast<double>(buffer->loopFrame.load(std::memory_order_relaxed)) /
                                      buffer->sampleRate;
                }
                for (unsigned int channel = 0; channel < mChannels; ++channel)
                    destination[channel * stride + i] = buffer->samples[slot * mChannels + channel];
            }
            buffer->readOffset.store(read + count, std::memory_order_release);
        }

        // An underrun is not EOF. Supplying silence prevents the mixer
        // from seeking back to the loop point while a worker is filling.
        for (unsigned int channel = 0; channel < mChannels; ++channel)
            std::fill_n(destination + channel * stride + count, frames - count, 0.0f);
        return frames;
    }

    result seek(double seconds, float *, unsigned int) override
    {
        double frame = seconds * buffer->sampleRate;
        if (!std::isfinite(frame) || frame < 0 || frame > std::numeric_limits<unsigned int>::max() ||
            (buffer->length >= 0 && frame > buffer->length) ||
            buffer->failed.load(std::memory_order_acquire))
            return INVALID_PARAMETER;
        stoppedAtLoop = false;
        mStreamPosition = seconds;
        buffer->seekFrame.store(static_cast<unsigned int>(frame), std::memory_order_relaxed);
        buffer->seekRequest.store(++generation, std::memory_order_release);
        return SO_NO_ERROR;
    }

    result rewind() override { return seek(0, nullptr, 0); }

private:
    std::shared_ptr<StreamBuffer> buffer;
    unsigned int generation = 0;
    bool stoppedAtLoop = false;
};

class BufferedWavStream : public WavStream
{
public:
    ~BufferedWavStream() override { clearStream(); }

    void clearStream()
    {
        stop();
        input.reset();
        delete[] mFilename;
        delete mMemFile;
        mFilename = nullptr;
        mMemFile = nullptr;
        mStreamFile = nullptr;
        mSampleCount = 0;
    }

    result loadStream(BBObject *stream, unsigned int length)
    {
        clearStream();
        auto candidate = std::make_shared<StreamInput>(bmx_soloud_streamfile_new(stream), length);
        StreamCursor probe(candidate);
        StreamDecoder decoder(probe);
        if (!decoder.available() || decoder.channels <= 0 || decoder.channels > MAX_CHANNELS ||
            decoder.hertz <= 0 || !decoder.frames)
            return FILE_LOAD_FAILED;
        mChannels = decoder.channels;
        mBaseSamplerate = static_cast<float>(decoder.hertz);
        frames = decoder.frames;
        input = std::move(candidate);
        return SO_NO_ERROR;
    }

    double streamLength()
    {
        if (!input)
            return getLength();
        return frames < 0 ? -1.0 : static_cast<double>(frames) / mBaseSamplerate;
    }

    AudioSourceInstance *createInstance() override
    {
        if (!input)
            return WavStream::createInstance();
        auto buffer = std::make_shared<StreamBuffer>(*this, input, frames);
        auto job = std::unique_ptr<std::shared_ptr<StreamBuffer>>(new std::shared_ptr<StreamBuffer>(buffer));
        // Use the BlitzMax thread launcher so foreign decoder callbacks have
        // both a registered GC stack and BlitzMax thread-local state.
        auto *argument = job.release();
        if (!audio_soloud_file_TSoloudBufferedInput_StartWorker(reinterpret_cast<unsigned char *>(argument)))
        {
            delete argument;
            buffer->input.reset();
            buffer->failed.store(true, std::memory_order_release);
        }
        return new BufferedVoice(buffer);
    }

private:
    std::shared_ptr<StreamInput> input;
    BBLONG frames = -1;
};
}

extern "C" {
void bmx_soloud_decode_stream(unsigned char *context)
{
    std::unique_ptr<std::shared_ptr<StreamBuffer>> job(
        reinterpret_cast<std::shared_ptr<StreamBuffer> *>(context));
    std::shared_ptr<StreamBuffer> buffer = std::move(*job);
    job.reset();
    buffer->decode();
    // A final release can close a BlitzMax stream. Do it on this registered
    // worker, even if SoLoud has already discarded its voice.
    buffer->input.reset();
}

SoLoud::WavStream *bmx_soloud_buffered_stream_create()
{
    return new BufferedWavStream();
}

void bmx_soloud_buffered_stream_clear(BufferedWavStream *stream)
{
    stream->clearStream();
}

int bmx_soloud_buffered_stream_load(BufferedWavStream *stream, BBObject *input, unsigned int length)
{
    return stream->loadStream(input, length);
}

double bmx_soloud_buffered_stream_length(BufferedWavStream *stream)
{
    return stream->streamLength();
}

int bmx_soloud_decoder_cursor_size(StreamCursor *cursor)
{
    return cursor->length();
}

int bmx_soloud_decoder_cursor_pos(StreamCursor *cursor)
{
    return cursor->pos();
}

void bmx_soloud_decoder_cursor_seek(StreamCursor *cursor, int position)
{
    cursor->seek(position);
}

int bmx_soloud_decoder_cursor_read(StreamCursor *cursor, unsigned char *destination, unsigned int count)
{
    return cursor->read(destination, count);
}

}
