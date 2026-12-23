#pragma once
#include <winpcmfork.h>
#include <cstdio>
#include <stdexcept>
#include <vector>

class Wave {
    FILE* file{};
    UINT32 channels{}, rate{}, bytes{};
    std::vector<float> silence;
    void write(const void* data, size_t count) {
        if (fwrite(data, 1, count, file) != count)
            throw std::runtime_error("WAV write failed");
    }
    void word(UINT32 value) { write(&value, sizeof(value)); }
    void header() {
        if (_fseeki64(file, 0, SEEK_SET))
            throw std::runtime_error("WAV seek failed");
        write("RIFF", 4);
        word(50 + bytes);
        write("WAVEfmt ", 8);
        word(18);
        WAVEFORMATEX format{
            WAVE_FORMAT_IEEE_FLOAT, WORD(channels), rate, rate * channels * 4, WORD(channels * 4), 32, 0};
        static_assert(sizeof(format) == 18);
        write(&format, sizeof(format));
        write("fact", 4);
        word(4);
        word(bytes / (4 * channels));
        write("data", 4);
        word(bytes);
    }

  public:
    Wave() = default;
    Wave(const Wave&) = delete;
    ~Wave() {
        if (file) {
            try {
                header();
            } catch (...) {
            }
            fclose(file);
        }
    }
    void append(PCWSTR path, const WPF_Packet& packet, const float* pcm) {
        if (!file) {
            channels = packet.channels;
            rate = packet.sampleRate;
            if (_wfopen_s(&file, path, L"wb"))
                throw std::runtime_error("Cannot open WAV output");
            header();
        }
        if (channels != packet.channels || rate != packet.sampleRate)
            throw std::runtime_error("Recording format changed");
        const auto count = size_t(packet.frames) * channels;
        if (count > (UINT32_MAX - 50 - bytes) / sizeof(float))
            throw std::runtime_error("RIFF size limit reached");
        if (packet.flags & WPF_PACKET_SILENT) {
            if (silence.size() < count)
                silence.resize(count);
            pcm = silence.data();
        }
        write(pcm, count * sizeof(float));
        bytes += UINT32(count * sizeof(float));
    }
    void finish() {
        if (!file)
            return;
        header();
        auto result = fclose(file);
        file = nullptr;
        if (result)
            throw std::runtime_error("WAV finalize failed");
    }
};
