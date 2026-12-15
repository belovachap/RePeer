// Copyright (c) 2012-2025 The Peercoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qt/mintingview.h>
#include <qt/clientmodel.h>
#include <qt/guiutil.h>
#include <qt/walletmodel.h>

#include <clientversion.h>
#include <chain.h>
#include <chainparams.h>
#include <interfaces/node.h>
#include <key_io.h>
#include <node/miner.h>
#include <outputtype.h>
#include <pow.h>
#include <util/system.h>
#include <validation.h>
#include <wallet/wallet.h>

#include <memory>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

#include <QAudio>
#include <QAudioFormat>
#include <QAudioDevice>
#include <QAudioSink>
#include <QDateTime>
#include <QBuffer>
#include <QHBoxLayout>
#include <QIcon>
#include <QIODevice>
#include <QLabel>
#include <QMediaDevices>
#include <QMetaObject>
#include <QMessageBox>
#include <QProgressBar>
#include <QSize>
#include <QSizePolicy>
#include <QTimer>
#include <QVBoxLayout>
#include <QPushButton>

//! How long a single "Mint Block!" attempt searches for a proof-of-stake
//! kernel for, in milliseconds. The slot machine animation and its music run
//! for at least this long, so that the reels are spinning for the whole of the
//! search.
static constexpr int64_t MINT_DURATION_MS{3000};

//! Number of milliseconds between frames of the slot machine icon animation.
static constexpr int MINT_ANIMATION_INTERVAL_MS{80};

//! Minimum duration of the slot machine icon animation, in milliseconds. It is
//! the duration of the kernel hashing search, so that the reels spin for at
//! least as long as the search runs. The animation keeps spinning beyond it
//! for as long as the minting attempt is still running, so that it never comes
//! to a halt before the search does.
static constexpr int64_t MINT_ANIMATION_MIN_DURATION_MS{MINT_DURATION_MS};

//! Interval at which the progress reported by the minting thread is polled and
//! shown, in milliseconds. Polling at a fixed rate keeps the amount of GUI work
//! per second constant, no matter how fast the kernel hashes are being computed.
static constexpr int MINT_PROGRESS_INTERVAL_MS{100};

//! Length of the burst of silence played to initialize the audio backend, in
//! milliseconds.
static constexpr int AUDIO_WARM_UP_MS{250};

//! Frames of the slot machine icon used to pull the lever down and back up.
static const QStringList MINT_LEVER_FRAMES{
    QStringLiteral(":/icons/mint_block_1"),
    QStringLiteral(":/icons/mint_block_2"),
    QStringLiteral(":/icons/mint_block_1"),
};

//! Frames of the slot machine icon used to keep the coin wheels spinning.
static const QStringList MINT_SPIN_FRAMES{
    QStringLiteral(":/icons/mint_block_3"),
    QStringLiteral(":/icons/mint_block_4"),
    QStringLiteral(":/icons/mint_block_5"),
};

//! Plays the mechanical sound of the slot machine lever being pulled, and of
//! the spring that is loaded by it just before the reels start to turn.
//!
//! The waveform is synthesized at runtime rather than shipped as a binary audio
//! asset: a quiet, accelerating ratchet over a rising spring tension is all that
//! is needed to suggest the mechanism being wound up.
//!
//! The sound is deliberately shorter than the lever animation, so that it has
//! finished by the time the reels start spinning and the slot machine melody
//! begins.
struct MintingView::LeverSound
{
    LeverSound() : m_pcm{Synthesize()}, m_buffer{std::make_unique<QBuffer>(&m_pcm)}
    {
        m_buffer->open(QIODevice::ReadOnly);
    }

    ~LeverSound() { Stop(); }

    LeverSound(const LeverSound&) = delete;
    LeverSound& operator=(const LeverSound&) = delete;

    //! Play the sound, interrupting any playback that is still in progress.
    void Play()
    {
        Stop();

        const QAudioFormat format{MakeFormat()};
        if (!format.isValid()) return;

        auto sink{std::make_unique<QAudioSink>(format)};
        if (sink->error() != QAudio::NoError) {
            // No audio output device is available; fail silently.
            return;
        }

        m_buffer->seek(0);
        m_sink = std::move(sink);
        m_sink->start(m_buffer.get());
    }

    //! Stop any playback that is still in progress.
    void Stop()
    {
        if (m_sink) {
            m_sink->stop();
            m_sink.reset();
        }
    }

private:
    static constexpr int SAMPLE_RATE{44100};
    //! Length of the sound. The lever animation runs for three frames of
    //! MINT_ANIMATION_INTERVAL_MS each, so the sound is kept a little shorter
    //! than that, to leave room for the reel music to start cleanly.
    static constexpr int DURATION_MS{200};
    //! Number of ratchet clicks, which get progressively closer together.
    static constexpr int NUM_CLICKS{9};
    //! Length of the fade out applied to the very end of the sound, in
    //! milliseconds.
    static constexpr int FADE_OUT_MS{10};
    //! Peak amplitude of the synthesized waveform. Deliberately well below the
    //! maximum, so that the sound is not jarring.
    static constexpr double AMPLITUDE{0.35};

    static QAudioFormat MakeFormat()
    {
        QAudioFormat format;
        format.setSampleRate(SAMPLE_RATE);
        format.setChannelCount(1);
        format.setSampleFormat(QAudioFormat::Int16);
        return format;
    }

    //! Synthesize the sound of the spring being loaded.
    //!
    //! A series of ratchet clicks that get progressively closer together, over a
    //! quiet tone whose pitch rises steadily, as if the spring were being
    //! tensioned. Both fade out at the very end, so that the sound does not end
    //! with a click.
    static QByteArray Synthesize()
    {
        constexpr double TWO_PI{6.2831853071795864769};

        const double duration_s{static_cast<double>(DURATION_MS) / 1000.0};
        const size_t num_samples{static_cast<size_t>(SAMPLE_RATE) * DURATION_MS / 1000};
        std::vector<double> samples(num_samples, 0.0);

        // Deterministic pseudo-random noise, so that the sound is identical on
        // every playback and no additional dependencies are needed.
        uint32_t noise_state{0x2545F491};
        const auto next_noise = [&noise_state]() {
            noise_state ^= noise_state << 13;
            noise_state ^= noise_state >> 17;
            noise_state ^= noise_state << 5;
            return static_cast<double>(noise_state) / 2147483648.0 - 1.0;
        };

        // The ratchet clicks accelerate as the spring is wound up: the interval
        // between two consecutive clicks shrinks geometrically.
        double click_time{0.0};
        double click_interval{duration_s / 5.0};
        for (int click = 0; click < NUM_CLICKS && click_time < duration_s; ++click) {
            const size_t begin{static_cast<size_t>(click_time * SAMPLE_RATE)};
            // Every click is a short burst of noise resonating at a slightly
            // rising pitch, with an immediate attack and a very fast decay.
            const size_t span{static_cast<size_t>(0.020 * SAMPLE_RATE)};
            const double freq{900.0 + 500.0 * click / NUM_CLICKS};
            for (size_t i = 0; i < span && begin + i < num_samples; ++i) {
                const double t{static_cast<double>(i) / SAMPLE_RATE};
                const double envelope{std::exp(-t * 180.0)};
                samples[begin + i] += 0.6 * envelope * (next_noise() + std::sin(TWO_PI * freq * t));
            }
            click_time += click_interval;
            click_interval *= 0.78;
        }

        // Underneath the clicks, a quiet tone whose pitch rises steadily, as if
        // the spring were being tensioned. It swells towards the end of the
        // sound, and fades out again so that it does not end abruptly.
        const double fade{duration_s / 8.0};
        for (size_t i = 0; i < num_samples; ++i) {
            const double t{static_cast<double>(i) / SAMPLE_RATE};
            const double fraction{t / duration_s};
            const double freq{220.0 + 330.0 * fraction * fraction};
            double envelope{0.25 * fraction};
            if (t > duration_s - fade) envelope *= (duration_s - t) / fade;
            samples[i] += envelope * std::sin(TWO_PI * freq * t);
        }

        QByteArray pcm;
        pcm.reserve(static_cast<int>(num_samples * sizeof(int16_t)));
        // Fade the very end out, so that the sound does not end with a click
        // even when a ratchet click is still ringing.
        const size_t fade_samples{static_cast<size_t>(FADE_OUT_MS) * SAMPLE_RATE / 1000};
        for (size_t i = 0; i < num_samples; ++i) {
            double fade{1.0};
            if (i >= num_samples - fade_samples) {
                fade = static_cast<double>(num_samples - i) / static_cast<double>(fade_samples);
            }
            const int16_t value{static_cast<int16_t>(std::clamp(samples[i] * fade * AMPLITUDE, -1.0, 1.0) * 32767.0)};
            pcm.append(reinterpret_cast<const char*>(&value), sizeof(value));
        }
        return pcm;
    }

    std::unique_ptr<QAudioSink> m_sink;
    std::unique_ptr<QBuffer> m_buffer;
    QByteArray m_pcm;
};

//! A read-only device that endlessly repeats a fixed PCM buffer.
//!
//! QAudioSink stops as soon as the device it reads from reaches its end, and a
//! sink that has stopped cannot be restarted. Playing every iteration of the
//! melody with a freshly created sink therefore leaves an audible gap between
//! the iterations. Feeding the sink a device that never reaches its end instead
//! makes the melody loop without any interruption.
class LoopingPcmDevice : public QIODevice
{
public:
    explicit LoopingPcmDevice(QByteArray pcm) : m_pcm{std::move(pcm)}
    {
        open(QIODevice::ReadOnly);
    }

    LoopingPcmDevice(const LoopingPcmDevice&) = delete;
    LoopingPcmDevice& operator=(const LoopingPcmDevice&) = delete;

    //! Rewind to the beginning of the melody.
    void Rewind() { m_pos = 0; }

    qint64 readData(char* data, qint64 max_len) override
    {
        if (m_pcm.isEmpty() || max_len <= 0) return -1;

        qint64 read{0};
        while (read < max_len) {
            const qint64 chunk{std::min(max_len - read, static_cast<qint64>(m_pcm.size()) - m_pos)};
            std::memcpy(data + read, m_pcm.data() + m_pos, static_cast<size_t>(chunk));
            read += chunk;
            // Wrap around onto the beginning of the melody, so that it is played
            // over and over without the device ever reaching its end.
            m_pos = (m_pos + chunk) % static_cast<qint64>(m_pcm.size());
        }
        return read;
    }

    qint64 writeData(const char*, qint64) override { return -1; }

    //! Always false: the melody has no end.
    bool atEnd() const override { return false; }

    //! QAudioSink only reads from the device for as long as it reports available
    //! data, so always report the whole melody as being available.
    qint64 bytesAvailable() const override { return m_pcm.size(); }

    bool seek(qint64 pos) override
    {
        m_pos = std::max<qint64>(0, std::min<qint64>(pos, static_cast<qint64>(m_pcm.size())));
        return true;
    }

    qint64 pos() const override { return m_pos; }
    qint64 size() const override { return m_pcm.size(); }

private:
    QByteArray m_pcm;
    qint64 m_pos{0};
};

//! Plays a repeating slot machine melody while the reels are spinning.
//!
//! The melody is synthesized at runtime rather than shipped as a binary audio
//! asset: a short, looping arpeggio is all that is needed to suggest the
//! mechanical whir of the reels in motion.
struct MintingView::SpinMusic
{
    SpinMusic() : m_device{Synthesize()} {}

    ~SpinMusic() { Stop(); }

    SpinMusic(const SpinMusic&) = delete;
    SpinMusic& operator=(const SpinMusic&) = delete;

    //! Start playing the melody from the beginning, interrupting any playback
    //! that is still in progress.
    //! Start playing the melody, interrupting any playback still in progress.
    void Play()
    {
        Stop();

        const QAudioFormat format{MakeFormat()};
        if (!format.isValid()) return;

        auto sink{std::make_unique<QAudioSink>(format)};
        if (sink->error() != QAudio::NoError) {
            // No audio output device is available; fail silently.
            return;
        }

        m_device.Rewind();
        m_sink = std::move(sink);
        // The device never reaches its end, so this single sink plays the melody
        // over and over again. Nothing has to be torn down and set up between
        // iterations, which is what makes the loop seamless.
        m_sink->start(&m_device);
    }

    //! Stop any playback that is still in progress.
    void Stop()
    {
        if (m_sink) {
            m_sink->stop();
            m_sink.reset();
        }
    }

private:
    static constexpr int SAMPLE_RATE{44100};
    static constexpr int LOOP_DURATION_MS{1000};

    static QAudioFormat MakeFormat()
    {
        QAudioFormat format;
        format.setSampleRate(SAMPLE_RATE);
        format.setChannelCount(1);
        format.setSampleFormat(QAudioFormat::Int16);
        return format;
    }

    //! Synthesize one complete iteration of the melody.
    //!
    //! The result is exactly periodic. Every note is rendered with an envelope
    //! that ramps up from silence and fades back down to silence, so that no
    //! note is ever cut off mid-waveform, and the notes are rendered into a
    //! buffer that wraps around onto itself, so that the tail of the last note
    //! flows into the attack of the first one. Repeating the buffer back to back
    //! is therefore indistinguishable from playing it just once.
    static QByteArray Synthesize()
    {
        constexpr double TWO_PI{6.2831853071795864769};

        // An ascending arpeggio that repeats, evoking a slot machine spinning.
        static const double notes[] = {
            523.25, 659.25, 783.99, 1046.50,
            783.99, 659.25, 523.25, 659.25,
        };
        constexpr int NUM_NOTES{8};

        const size_t num_samples{static_cast<size_t>(SAMPLE_RATE) * LOOP_DURATION_MS / 1000};
        std::vector<double> samples(num_samples, 0.0);

        for (int note = 0; note < NUM_NOTES; ++note) {
            const double freq{notes[note]};
            // The notes tile the buffer exactly, so that the buffer holds a whole
            // number of complete melodies.
            const size_t begin{static_cast<size_t>(note) * num_samples / NUM_NOTES};
            const size_t slot{static_cast<size_t>(note + 1) * num_samples / NUM_NOTES - begin};
            // Every note is a little longer than its slot, so that consecutive
            // notes overlap and the arpeggio sounds legato rather than staccato.
            const size_t span{slot + slot / 2};
            const size_t attack{span / 8};
            const size_t fade{span / 4};

            for (size_t i = 0; i < span; ++i) {
                const double note_t{static_cast<double>(i) / SAMPLE_RATE};
                // A short attack and an exponential decay give the notes a plucked
                // character, while the final fade brings every note back down to
                // silence so that it is never cut off mid-waveform.
                double envelope{std::exp(-3.0 * static_cast<double>(i) / static_cast<double>(span))};
                if (i < attack) envelope *= static_cast<double>(i) / static_cast<double>(attack);
                if (i >= span - fade) envelope *= static_cast<double>(span - i) / static_cast<double>(fade);

                // Main tone plus a second harmonic for a brighter, more mechanical timbre.
                const double sample{0.55 * std::sin(TWO_PI * freq * note_t)
                                   + 0.30 * std::sin(TWO_PI * freq * 2.0 * note_t)};
                // Wrap around onto the beginning of the buffer, so that the tail of
                // the last note flows into the attack of the first one.
                samples[(begin + i) % num_samples] += sample * envelope;
            }
        }

        QByteArray pcm;
        pcm.reserve(static_cast<int>(num_samples * sizeof(int16_t)));
        for (const double sample : samples) {
            const int16_t value{static_cast<int16_t>(std::clamp(sample, -1.0, 1.0) * 22000.0)};
            pcm.append(reinterpret_cast<const char*>(&value), sizeof(value));
        }
        return pcm;
    }

    std::unique_ptr<QAudioSink> m_sink;
    //! The melody, played back endlessly by a single sink.
    LoopingPcmDevice m_device;
};

//! The implementation of OutcomeSound: synthesizes the melody that belongs to
//! the outcome that is played, and plays it.
//!
//! The waveforms are synthesized at runtime rather than shipped as binary audio
//! assets: a two second, descending "womp womp" is all that is needed to convey
//! that the reels came up empty, and a two second, ascending fanfare is all
//! that is needed to convey that they came up with a block.
class OutcomeSound::Impl
{
public:
    Impl() = default;

    ~Impl() { Stop(); }

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    //! Play the melody belonging to the given outcome, interrupting any
    //! playback that is still in progress.
    void Play(Outcome outcome)
    {
        Stop();

        const QAudioFormat format{MakeFormat()};
        if (!format.isValid()) return;

        auto sink{std::make_unique<QAudioSink>(format)};
        if (sink->error() != QAudio::NoError) {
            // No audio output device is available; fail silently.
            return;
        }

        // The waveform of an outcome is synthesized the first time that outcome
        // is played, and reused from then on.
        const size_t index{static_cast<size_t>(outcome)};
        if (!m_pcm[index]) {
            m_pcm[index] = std::make_unique<QByteArray>(Synthesize(outcome));
            m_buffer[index] = std::make_unique<QBuffer>(m_pcm[index].get());
            m_buffer[index]->open(QIODevice::ReadOnly);
        }

        m_buffer[index]->seek(0);
        m_sink = std::move(sink);
        m_sink->start(m_buffer[index].get());
    }

    //! Stop any playback that is still in progress.
    void Stop()
    {
        if (m_sink) {
            m_sink->stop();
            m_sink.reset();
        }
    }

private:
    static constexpr int SAMPLE_RATE{44100};
    static constexpr int DURATION_MS{2000};
    //! Length of the fade out applied to the very end of the melody, in seconds.
    static constexpr double FADE_OUT_S{0.1};

    static QAudioFormat MakeFormat()
    {
        QAudioFormat format;
        format.setSampleRate(SAMPLE_RATE);
        format.setChannelCount(1);
        format.setSampleFormat(QAudioFormat::Int16);
        return format;
    }

    //! Synthesize the melody belonging to the given outcome.
    //!
    //! Every note of the descending melody droops in pitch towards its end and
    //! wobbles slightly, which is what makes it sound dejected rather than
    //! merely low. Every note of the ascending melody rises to the next one and
    //! carries a fast shimmer, which is what makes it sound triumphant rather
    //! than merely high. The very end of both melodies fades out, so that they
    //! do not end with a click.
    static QByteArray Synthesize(Outcome outcome)
    {
        constexpr double TWO_PI{6.2831853071795864769};

        // A descending arpeggio, evoking the classic "womp womp" of a missed
        // opportunity, and an ascending one, evoking the classic little fanfare
        // of a win.
        static const double failure_notes[] = {293.66, 277.18, 261.63, 246.94};
        static const double success_notes[] = {523.25, 659.25, 783.99, 1046.50};
        const double* const notes{outcome == Outcome::Success ? success_notes : failure_notes};
        constexpr int NUM_NOTES{4};

        const double duration_s{static_cast<double>(DURATION_MS) / 1000.0};
        const double note_duration_s{duration_s / NUM_NOTES};
        const size_t num_samples{static_cast<size_t>(SAMPLE_RATE) * DURATION_MS / 1000};
        QByteArray pcm;
        pcm.reserve(static_cast<int>(num_samples * sizeof(int16_t)));

        for (size_t i = 0; i < num_samples; ++i) {
            const double t{static_cast<double>(i) / SAMPLE_RATE};
            const int note_idx{std::min<int>(static_cast<int>(t / note_duration_s), NUM_NOTES - 1)};
            const double note_t{t - note_idx * note_duration_s};
            double envelope;
            double phase;
            double sample;
            if (outcome == Outcome::Success) {
                // A very short attack and an exponential decay give every note a
                // bright, plucked character.
                envelope = std::min(1.0, note_t / 0.01) * std::exp(-2.5 * note_t / note_duration_s);
                // Main tone plus a second and third harmonic for a bright,
                // brassy timbre, with a fast shimmer as if the melody were
                // sparkling.
                phase = TWO_PI * notes[note_idx] * note_t + 0.05 * std::sin(TWO_PI * 7.0 * note_t);
                sample = 0.50 * std::sin(phase)
                       + 0.25 * std::sin(2.0 * phase)
                       + 0.12 * std::sin(3.0 * phase);
            } else {
                // The pitch droops towards the end of every note.
                const double droop{1.0 - 0.06 * note_t / note_duration_s};
                const double freq{notes[note_idx] * droop};
                // A short attack and an exponential decay give every note a
                // plucked, accordion-like character.
                envelope = std::min(1.0, note_t / 0.02) * std::exp(-2.0 * note_t / note_duration_s);
                // Main tone plus a second harmonic for a slightly brassy timbre,
                // with a slow vibrato as if the melody were sighing.
                phase = TWO_PI * freq * note_t + 0.08 * std::sin(TWO_PI * 5.5 * note_t);
                sample = 0.55 * std::sin(phase) + 0.30 * std::sin(2.0 * phase);
            }
            // Fade the very end out, so that the melody does not end with a click.
            const double fade{t > duration_s - FADE_OUT_S
                                  ? std::max(0.0, (duration_s - t) / FADE_OUT_S)
                                  : 1.0};
            const int16_t value{static_cast<int16_t>(std::clamp(sample * envelope * fade, -1.0, 1.0) * 22000.0)};
            pcm.append(reinterpret_cast<const char*>(&value), sizeof(value));
        }
        return pcm;
    }

    std::unique_ptr<QAudioSink> m_sink;
    //! The synthesized waveform of each outcome, and the device that plays it
    //! back. The devices are declared after the waveforms, so that they are
    //! destroyed before the waveforms they point into.
    std::array<std::unique_ptr<QByteArray>, 2> m_pcm;
    std::array<std::unique_ptr<QBuffer>, 2> m_buffer;
};

OutcomeSound::OutcomeSound() : m_impl{std::make_unique<Impl>()} {}

OutcomeSound::~OutcomeSound() = default;

void OutcomeSound::Play(Outcome outcome) { m_impl->Play(outcome); }

void OutcomeSound::Stop() { m_impl->Stop(); }

//! Create the audio format used by the sound effects on the minting page.
static QAudioFormat MakeAudioFormat()
{
    QAudioFormat format;
    format.setSampleRate(44100);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    return format;
}

//! Initialize the audio backend, so that the first minting attempt does not
//! have to pay the cost of opening an audio output device.
//!
//! The first time a QAudioSink is created, the audio backend has to load its
//! client library, connect to the system sound server and enumerate the
//! available output devices. That can take a considerable amount of time, and
//! doing it on the GUI thread in the middle of the slot machine animation makes
//! the animation stutter and the music drop out. Playing a short burst of
//! silence up front moves that cost out of the way.
void MintingView::warmUpAudio()
{
    const QAudioFormat format{MakeAudioFormat()};
    if (!format.isValid()) return;

    // Enumerating the audio devices is itself part of the set up cost.
    const QAudioDevice device{QMediaDevices::defaultAudioOutput()};
    if (!device.isNull() && !device.isFormatSupported(format)) return;

    auto sink{std::make_unique<QAudioSink>(format)};
    if (sink->error() != QAudio::NoError) {
        // No audio output device is available; fail silently.
        return;
    }

    // Play a short burst of silence, so that the whole path - opening the
    // device, starting the stream, refilling its buffer and tearing it down
    // again - has been exercised by the time a minting attempt is made.
    QByteArray pcm;
    pcm.resize(44100 * AUDIO_WARM_UP_MS / 1000 * static_cast<int>(sizeof(int16_t)));
    auto silence{std::make_unique<LoopingPcmDevice>(std::move(pcm))};

    // Keep the sink and its device alive until the burst has been played out,
    // and then let them go. Moving them into the callback is what keeps them
    // alive until then.
    QTimer::singleShot(AUDIO_WARM_UP_MS, [sink{std::move(sink)}, device{std::move(silence)}] {
        sink->stop();
    });
}

MintingView::MintingView(QWidget *parent) :
    QWidget(parent), model(0)
{
    mintButton = new QPushButton(tr("Mint Block!"), this);
    mintButton->setToolTip(tr("Try to mint a block using the coins in this wallet"));
    mintButton->setIcon(QIcon(QStringLiteral(":/icons/mint_block")));
    mintButton->setIconSize(QSize(96, 96));

    mintAttemptsLabel = new QLabel(tr("Attempts: 0"), this);

    mintLastRollLabel = new QLabel(tr("Last Lever Pull: never"), this);
    mintLastRollLabel->setToolTip(tr("The date and time of the most recent time the \"Mint Block!\" button was pressed"));

    mintKernelAttemptsLabel = new QLabel(tr("Kernel Hashes: 0"), this);
    mintKernelAttemptsLabel->setToolTip(tr("The number of proof-of-stake kernel hashes computed across all minting attempts"));

    mintHighestDifficultyLabel = new QLabel(tr("Highest Difficulty: 0"), this);
    mintHighestDifficultyLabel->setToolTip(tr("The highest difficulty achieved across all minting attempts, and the percentage of the target difficulty that it represents"));

    // The same information that the information window shows is reproduced here.
    mintClientVersionLabel = new QLabel(this);
    mintClientUserAgentLabel = new QLabel(this);
    mintDataDirLabel = new QLabel(this);
    mintBlocksDirLabel = new QLabel(this);
    mintStartupTimeLabel = new QLabel(this);
    mintNetworkLabel = new QLabel(this);
    mintConnectionsLabel = new QLabel(this);
    mintBlocksLabel = new QLabel(this);
    mintLastBlockTimeLabel = new QLabel(this);
    mintMempoolTxsLabel = new QLabel(this);
    mintMempoolSizeLabel = new QLabel(this);

    mintProgressBar = new QProgressBar(this);
    mintProgressBar->setRange(0, 1000);
    mintProgressBar->setValue(0);
    // A maximum width only caps the bar: the stretch item in the row below
    // absorbs all the extra space, so the bar would stay at its size hint.
    // A minimum width is what actually makes the bar wider.
    mintProgressBar->setMinimumWidth(600);
    // Allow the bar to grow further when the window is resized.
    mintProgressBar->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    mintProgressBar->setFormat(tr("0.000‰ of target difficulty"));
    mintProgressBar->setToolTip(tr("The best difficulty achieved so far, relative to the target difficulty"));

    mintStatusLabel = new QLabel(this);
    mintStatusLabel->setToolTip(tr("The outcome of the most recent minting attempt"));
    mintStatusLabel->hide();

    // The mint button, the progress bar and the status icon share a row
    // aligned to the left edge of the window.
    QHBoxLayout *mintButtonLayout = new QHBoxLayout();
    mintButtonLayout->setContentsMargins(0,0,0,0);
    mintButtonLayout->addWidget(mintButton);
    mintButtonLayout->addWidget(mintProgressBar);
    mintButtonLayout->addWidget(mintStatusLabel);
    // Give the progress bar all the remaining horizontal space instead of
    // letting a stretch item absorb it.
    mintButtonLayout->setStretchFactor(mintProgressBar, 1);

    // The attempt counter is shown on the row below the mint button.
    QHBoxLayout *mintAttemptsLayout = new QHBoxLayout();
    mintAttemptsLayout->setContentsMargins(0,0,0,0);
    mintAttemptsLayout->addWidget(mintAttemptsLabel);
    mintAttemptsLayout->addStretch(1);

    // The date and time of the most recent attempt is shown on the row below the attempt counter.
    QHBoxLayout *mintLastRollLayout = new QHBoxLayout();
    mintLastRollLayout->setContentsMargins(0,0,0,0);
    mintLastRollLayout->addWidget(mintLastRollLabel);
    mintLastRollLayout->addStretch(1);

    // The number of kernel hashes computed is shown on the row below the attempt counter.
    QHBoxLayout *mintKernelAttemptsLayout = new QHBoxLayout();
    mintKernelAttemptsLayout->setContentsMargins(0,0,0,0);
    mintKernelAttemptsLayout->addWidget(mintKernelAttemptsLabel);
    mintKernelAttemptsLayout->addStretch(1);

    // The highest difficulty achieved is shown on the row below the attempt counter.
    QHBoxLayout *mintHighestDifficultyLayout = new QHBoxLayout();
    mintHighestDifficultyLayout->setContentsMargins(0,0,0,0);
    mintHighestDifficultyLayout->addWidget(mintHighestDifficultyLabel);
    mintHighestDifficultyLayout->addStretch(1);

    QVBoxLayout *vlayout = new QVBoxLayout(this);
    vlayout->setContentsMargins(0,0,0,0);
    vlayout->addLayout(mintButtonLayout);
    vlayout->addLayout(mintAttemptsLayout);
    vlayout->addLayout(mintLastRollLayout);
    vlayout->addLayout(mintKernelAttemptsLayout);
    vlayout->addLayout(mintHighestDifficultyLayout);

    // Every piece of information shown on the information window gets a row of
    // its own, below the minting statistics.
    const auto addInfoRow = [vlayout](QLabel *label) {
        QHBoxLayout *row = new QHBoxLayout();
        row->setContentsMargins(0,0,0,0);
        row->addWidget(label);
        row->addStretch(1);
        vlayout->addLayout(row);
    };
    addInfoRow(mintClientVersionLabel);
    addInfoRow(mintClientUserAgentLabel);
    addInfoRow(mintDataDirLabel);
    addInfoRow(mintBlocksDirLabel);
    addInfoRow(mintStartupTimeLabel);
    addInfoRow(mintNetworkLabel);
    addInfoRow(mintConnectionsLabel);
    addInfoRow(mintBlocksLabel);
    addInfoRow(mintLastBlockTimeLabel);
    addInfoRow(mintMempoolTxsLabel);
    addInfoRow(mintMempoolSizeLabel);

    vlayout->addStretch(1);

    connect(mintButton, &QPushButton::clicked, this, &MintingView::mintBlock);

    // Drives the slot machine icon animation while a minting attempt runs.
    m_animation_timer = new QTimer(this);
    m_animation_timer->setInterval(MINT_ANIMATION_INTERVAL_MS);
    connect(m_animation_timer, &QTimer::timeout, this, &MintingView::advanceMintAnimation);

    // Polls the progress reported by the minting thread at a fixed rate.
    m_progress_timer = new QTimer(this);
    m_progress_timer->setInterval(MINT_PROGRESS_INTERVAL_MS);
    connect(m_progress_timer, &QTimer::timeout, this, &MintingView::pollMintProgress);

    // Build the sound effects up front, so that neither the waveform synthesis
    // nor the first use of an audio device happens while the animation is
    // running.
    m_lever_sound = std::make_unique<LeverSound>();
    m_spin_music = std::make_unique<SpinMusic>();
    m_outcome_sound = std::make_unique<OutcomeSound>();
}

MintingView::~MintingView()
{
    // The minting thread posts queued events to this object, so it must not
    // outlive it.
    if (m_mint_thread && m_mint_thread->joinable()) m_mint_thread->join();
}


void MintingView::setModel(WalletModel *model)
{
    this->model = model;
}

void MintingView::setClientModel(ClientModel *_clientModel)
{
    clientModel = _clientModel;

    // The reproduced information is deliberately not refreshed automatically,
    // and is not shown at all until the first minting attempt has finished.
    // Every press of the "Mint Block!" button refreshes it exactly once, so
    // that the numbers only ever change as a result of an attempt.
}

void MintingView::updateSystemInfo()
{
    // Nothing can be shown until the client model is available.
    if (!clientModel) return;

    // The minting thread holds cs_main for the duration of its search, and the
    // block and mempool values below are read under cs_main and the mempool
    // lock. Reading them from the GUI thread would block it until the minting
    // thread releases those locks, which stalls the slot machine animation and
    // starves the audio output. Refresh them only when no attempt is running.
    if (m_minting) return;

    mintClientVersionLabel->setText(tr("Client Version: %1").arg(clientModel->formatFullVersion()));
    mintClientUserAgentLabel->setText(tr("User Agent: %1").arg(clientModel->formatSubVersion()));
    mintDataDirLabel->setText(tr("Data Directory: %1").arg(clientModel->dataDir()));
    mintBlocksDirLabel->setText(tr("Blocks Directory: %1").arg(clientModel->blocksDir()));
    mintStartupTimeLabel->setText(tr("Startup Time: %1").arg(clientModel->formatClientStartupTime()));
    mintNetworkLabel->setText(tr("Network: %1").arg(QString::fromStdString(Params().NetworkIDString())));

    QString connections = QString::number(clientModel->getNumConnections()) + " (";
    connections += tr("In:") + " " + QString::number(clientModel->getNumConnections(CONNECTIONS_IN)) + " / ";
    connections += tr("Out:") + " " + QString::number(clientModel->getNumConnections(CONNECTIONS_OUT)) + ")";
    if (!clientModel->node().getNetworkActive()) {
        connections += " (" + tr("Network activity disabled") + ")";
    }
    mintConnectionsLabel->setText(tr("Connections: %1").arg(connections));

    interfaces::Node& node{clientModel->node()};
    mintBlocksLabel->setText(tr("Blocks: %1").arg(node.getNumBlocks()));
    mintLastBlockTimeLabel->setText(tr("Last Block Time: %1")
                                        .arg(GUIUtil::dateTimeStr(QDateTime::fromSecsSinceEpoch(node.getLastBlockTime()).toLocalTime())));

    mintMempoolTxsLabel->setText(tr("Mempool Tx Count: %1").arg(node.getMempoolSize()));

    const size_t mempool_size{node.getMempoolDynamicUsage()};
    QString mempool_size_str;
    if (mempool_size < 1000000) {
        mempool_size_str = tr("%1 kB").arg(mempool_size / 1000.0, 0, 'f', 2);
    } else {
        mempool_size_str = tr("%1 MB").arg(mempool_size / 1000000.0, 0, 'f', 2);
    }
    mintMempoolSizeLabel->setText(tr("Mempool Size: %1").arg(mempool_size_str));
}

void MintingView::clearSystemInfo()
{
    for (QLabel* label : {mintClientVersionLabel, mintClientUserAgentLabel, mintDataDirLabel,
                          mintBlocksDirLabel, mintStartupTimeLabel, mintNetworkLabel,
                          mintConnectionsLabel, mintBlocksLabel, mintLastBlockTimeLabel,
                          mintMempoolTxsLabel, mintMempoolSizeLabel}) {
        label->clear();
    }
}

void MintingView::mintBlock()
{
    if (!model) return;
    // Ignore clicks while a minting attempt is already running.
    if (m_minting.exchange(true)) return;

    auto wallet{model->wallet().getWallet()};
    if (!wallet) {
        m_minting = false;
        QMessageBox::warning(this, tr("Mint Block"), tr("No wallet is available."));
        return;
    }

    if (wallet->IsLocked()) {
        m_minting = false;
        QMessageBox::warning(this, tr("Mint Block"), tr("The wallet must be unlocked to mint a block."));
        return;
    }

    // The minting thread outlives this function, so capture a pointer to the
    // chainstate manager rather than a reference to this local variable.
    ChainstateManager* chainman{&model->node().chainman()};

    // The proof-of-stake target has to be determined while cs_main is held, but
    // CreateCoinStake() takes cs_main itself, so it must not be held here.
    unsigned int nBits{0};
    bool synced{false};
    {
        LOCK(cs_main);
        const CBlockIndex* tip{chainman->ActiveChain().Tip()};
        if (tip) {
            nBits = GetNextTargetRequired(tip, true, Params().GetConsensus());
            synced = true;
        }
    }
    if (!synced) {
        m_minting = false;
        QMessageBox::warning(this, tr("Mint Block"), tr("The block chain is not yet synced."));
        return;
    }

    // A taproot kernel is paid out through an extra output that carries the
    // minter's public key, and that output is what signs the block. The minter
    // key is looked up through the destination's script, so the destination has
    // to be a pay to public key hash address: that is the only script type for
    // which the solver returns the public key hash that the key is looked up
    // by, and which the block signature is made over.
    auto op_dest{wallet->GetNewDestination(OutputType::LEGACY, "minter")};
    if (!op_dest) {
        m_minting = false;
        QMessageBox::warning(this, tr("Mint Block"), tr("Could not generate a minter address."));
        return;
    }
    const CTxDestination destination{*op_dest};

    // Clear the reproduced system information while the attempt is running, so
    // that the page is not cluttered with numbers that are about to change.
    clearSystemInfo();

    mintButton->setEnabled(false);
    m_mint_result.reset();
    // Count every press of the button, whether or not the attempt succeeds.
    ++m_mint_attempts;
    mintAttemptsLabel->setText(tr("Attempts: %1").arg(m_mint_attempts));
    // Record when the lever was last pulled, so that the user can see how long
    // it has been since the last attempt. The date and time are shown in the
    // conventional "Fri Dec 18 17:11:00 2026" format, rather than the locale
    // dependent one used elsewhere, so that it reads the same way as the
    // timestamps of the block chain itself.
    mintLastRollLabel->setText(tr("Last Lever Pull: %1")
                                   .arg(QDateTime::currentDateTime().toString(QStringLiteral("ddd MMM d HH:mm:ss yyyy"))));
    m_progress_attempts = 0;
    m_progress_max_difficulty = 0;
    m_progress_target_difficulty = 0;
    updateMintKernelAttempts(0);
    updateMintProgress(0, 0);
    setMintStatusIcon(QStringLiteral(":/icons/mint_pending"), tr("Minting…"));
    startMintAnimation();

    // Destroying a joinable std::thread calls std::terminate(). The previous
    // attempt queues its completion event as its last statement, so the GUI can
    // receive it before the worker thread has actually exited and stopped being
    // joinable. Reap the old thread here, before it is replaced.
    if (m_mint_thread && m_mint_thread->joinable()) m_mint_thread->join();

    // Hash with one thread per core, minus the one that is left free for the
    // GUI, and with at least one thread so that a single core processor still
    // mints at all.
    const int num_cores{std::max(1, GetNumCores())};
    const unsigned int num_threads{static_cast<unsigned int>(num_cores > 1 ? num_cores - 1 : 1)};

    std::cout << "[mint] MintingView: starting attempt " << m_mint_attempts
              << ", target nBits=" << nBits
              << ", cores=" << num_cores
              << ", threads=" << num_threads
              << ", destination=" << EncodeDestination(destination)
              << std::endl;

    // Run the minting attempt on a background thread so that the GUI stays
    // responsive. Progress is reported back through queued invocations.
    m_mint_thread = std::make_unique<std::thread>([this, wallet, chainman, nBits, destination, num_threads]() {
        wallet::MintingStats stats;
        // The kernel hash counter advances millions of times per second, and
        // posting a queued invocation for every update would saturate the GUI
        // thread. Store the latest values instead, and let the GUI poll them at
        // a fixed rate; anything the GUI has not yet seen is simply superseded.
        stats.progress_callback = [this](const wallet::MintingStats& s) {
            m_progress_attempts = static_cast<quint64>(s.attempts);
            m_progress_max_difficulty = s.max_difficulty;
            m_progress_target_difficulty = s.target_difficulty;
        };

        CMutableTransaction txCoinStake;
        // Finding a kernel is only half of a mint: the block that carries the
        // coinstake still has to be assembled and submitted, or it is never
        // validated, never relayed, and the wallet is never credited with it.
        const bool kernel_found{wallet->CreateCoinStake(*chainman, wallet.get(), nBits,
                                                        txCoinStake,
                                                        destination, &stats,
                                                        std::chrono::milliseconds{MINT_DURATION_MS},
                                                        num_threads)};
        std::cout << "[mint] MintingView: kernel search " << (kernel_found ? "succeeded" : "FAILED")
                  << ", hashes=" << stats.attempts
                  << ", max difficulty=" << stats.max_difficulty
                  << ", target difficulty=" << stats.target_difficulty
                  << std::endl;

        // Note that the submission is only attempted when a kernel was found,
        // so that a failure of one of the two steps can be told apart from the
        // other.
        const bool minted{kernel_found && node::SubmitCoinStake(*chainman, txCoinStake)};
        std::cout << "[mint] MintingView: attempt " << (minted ? "succeeded" : "FAILED") << std::endl;

        QMetaObject::invokeMethod(this, "mintFinished", Qt::QueuedConnection,
                                  Q_ARG(bool, minted),
                                  Q_ARG(quint64, static_cast<quint64>(stats.attempts)),
                                  Q_ARG(double, stats.max_difficulty),
                                  Q_ARG(double, stats.target_difficulty));
    });

    m_progress_timer->start();
}

void MintingView::updateMintProgress(double max_difficulty, double target_difficulty)
{
    const double fraction{target_difficulty > 0 ? max_difficulty / target_difficulty : 0};
    mintProgressBar->setValue(std::clamp<int64_t>(static_cast<int64_t>(fraction * 1000), 0, 1000));
    // setFormat() forces a relayout of the bar, so only call it when the text
    // actually changes.
    const QString format{tr("%1‰ of target difficulty").arg(fraction * 100, 0, 'f', 3)};
    if (mintProgressBar->format() != format) mintProgressBar->setFormat(format);
}

void MintingView::updateMintKernelAttempts(quint64 attempts)
{
    mintKernelAttemptsLabel->setText(tr("Kernel Hashes: %1").arg(attempts));
}

void MintingView::updateMintHighestDifficulty(double difficulty, double target_difficulty)
{
    if (difficulty > m_highest_difficulty) {
        m_highest_difficulty = difficulty;
        m_highest_difficulty_fraction = target_difficulty > 0 ? difficulty / target_difficulty : 0;
    }
    mintHighestDifficultyLabel->setText(tr("Highest Difficulty: %1 (%2% of target)")
                                            .arg(m_highest_difficulty, 0, 'g', 6)
                                            .arg(m_highest_difficulty_fraction * 100, 0, 'f', 3));
}

void MintingView::pollMintProgress()
{
    if (!m_minting) {
        m_progress_timer->stop();
        return;
    }
    const quint64 attempts{m_progress_attempts.load()};
    const double max_difficulty{m_progress_max_difficulty.load()};
    const double target_difficulty{m_progress_target_difficulty.load()};
    updateMintKernelAttempts(attempts);
    updateMintHighestDifficulty(max_difficulty, target_difficulty);
    updateMintProgress(max_difficulty, target_difficulty);
}

void MintingView::mintFinished(bool minted, quint64 attempts, double max_difficulty, double target_difficulty)
{
    std::cout << "[mint] MintingView: mintFinished, minted=" << minted
              << ", attempts=" << attempts
              << ", max difficulty=" << max_difficulty
              << ", target difficulty=" << target_difficulty
              << std::endl;

    updateMintKernelAttempts(attempts);
    updateMintHighestDifficulty(max_difficulty, target_difficulty);
    updateMintProgress(max_difficulty, target_difficulty);

    m_minting = false;

    // The result icon must stay as the pending question mark until the
    // animation has run for its full duration and the button is enabled again,
    // so remember the outcome instead of showing it right away.
    m_mint_result = minted;
    const QString summary{tr("Attempts: %1\nKernel hashes computed: %2\nMaximum difficulty achieved: %3\nTarget difficulty: %4")
                              .arg(m_mint_attempts)
                              .arg(attempts)
                              .arg(max_difficulty, 0, 'g', 6)
                              .arg(target_difficulty, 0, 'g', 6)};
    m_mint_result_tooltip = (minted ? tr("A block was minted.\n") : tr("No block could be minted.\n")) + summary;

    updateMintButtonEnabled();
}

void MintingView::setMintStatusIcon(const QString& icon_name, const QString& tooltip)
{
    mintStatusLabel->setPixmap(QIcon(icon_name).pixmap(32, 32));
    if (!tooltip.isEmpty()) mintStatusLabel->setToolTip(tooltip);
    mintStatusLabel->show();
}

void MintingView::setMintIconFrame(const QString& frame)
{
    // Rasterizing an SVG on every animation frame is expensive, so cache the
    // icon of every frame that is ever shown.
    auto cached{m_icon_cache.constFind(frame)};
    if (cached == m_icon_cache.constEnd()) {
        cached = m_icon_cache.insert(frame, QIcon(frame));
    }
    mintButton->setIcon(*cached);
}

void MintingView::startMintAnimation()
{
    // Pull the lever down and back up first, then keep the coin wheels
    // spinning until the minimum animation duration has elapsed.
    m_animation_frames = MINT_LEVER_FRAMES;
    m_animation_frame = 0;
    m_animation_spinning = false;
    m_animation_complete = false;
    m_animation_start = std::chrono::steady_clock::now();
    setMintIconFrame(m_animation_frames.at(m_animation_frame));
    m_animation_timer->start();

    // A previous attempt may still be sounding its outcome.
    if (m_outcome_sound) m_outcome_sound->Stop();

    // Sound the lever being pulled, in time with the lever frames.
    if (!m_lever_sound) m_lever_sound = std::make_unique<LeverSound>();
    m_lever_sound->Play();
}

void MintingView::advanceMintAnimation()
{
    ++m_animation_frame;
    if (m_animation_frame >= static_cast<int>(m_animation_frames.size())) {
        if (!m_animation_spinning) {
            m_animation_frames = MINT_SPIN_FRAMES;
            m_animation_spinning = true;
            // Start the slot machine music now that the reels are spinning.
            if (!m_spin_music) m_spin_music = std::make_unique<SpinMusic>();
            m_spin_music->Play();
        }
        m_animation_frame = 0;
    }

    // The animation runs for at least MINT_ANIMATION_MIN_DURATION_MS, which is
    // the duration of the kernel hashing search, and for as long as the
    // minting attempt is still running. The attempt does not end when the
    // search does: the block that carries the coinstake still has to be
    // assembled, validated and submitted afterwards, and stopping the reels at
    // the end of the search would leave them idle while that work is going on.
    const bool minimum_duration_elapsed{
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_animation_start).count()
            >= MINT_ANIMATION_MIN_DURATION_MS};
    if (m_animation_spinning && minimum_duration_elapsed && !m_minting) {
        // The animation has run for its full duration and the minting attempt
        // has finished, so stop the reels and the music along with them.
        stopMintAnimation();
        updateMintButtonEnabled();
        return;
    }

    setMintIconFrame(m_animation_frames.at(m_animation_frame));
}

void MintingView::stopMintAnimation()
{
    m_animation_timer->stop();
    m_animation_complete = true;
    if (m_spin_music) m_spin_music->Stop();
    setMintIconFrame(QStringLiteral(":/icons/mint_block"));
}

void MintingView::updateMintButtonEnabled()
{
    // Keep the button disabled until the minting attempt has finished and the
    // animation has run for its full duration.
    if (m_minting || !m_animation_complete || !m_mint_result.has_value()) return;

    stopMintAnimation();

    // Reveal the outcome of the minting attempt only now, so that the status
    // icon stays as the pending question mark for the whole animation.
    const bool minted{m_mint_result.value()};
    setMintStatusIcon(minted ? QStringLiteral(":/icons/mint_success")
                             : QStringLiteral(":/icons/mint_failed"),
                      m_mint_result_tooltip);
    m_mint_result.reset();

    // Sound the outcome of the attempt: the disappointment of having come up
    // empty, or the happiness of having produced a block.
    if (!m_outcome_sound) m_outcome_sound = std::make_unique<OutcomeSound>();
    m_outcome_sound->Play(minted ? OutcomeSound::Outcome::Success : OutcomeSound::Outcome::Failure);

    // Refresh the reproduced information window contents once, now that the
    // attempt has finished. This is the only place they are refreshed, so the
    // numbers only ever change as a result of a minting attempt.
    updateSystemInfo();

    mintButton->setEnabled(true);
}
