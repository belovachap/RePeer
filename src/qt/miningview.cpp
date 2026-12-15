// Copyright (c) 2012-2025 The Peercoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#include <qt/miningview.h>
#include <qt/clientmodel.h>
#include <qt/guiutil.h>
#include <qt/walletmodel.h>

#include <chainparams.h>
#include <clientversion.h>
#include <interfaces/node.h>
#include <node/miner.h>
#include <outputtype.h>
#include <util/system.h>
#include <validation.h>
#include <wallet/wallet.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#include <QAudio>
#include <QAudioFormat>
#include <QAudioSink>
#include <QBuffer>
#include <QDateTime>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMetaObject>
#include <QMessageBox>
#include <QIODevice>
#include <QProgressBar>
#include <QPushButton>
#include <QSize>
#include <QSizePolicy>
#include <QTimer>
#include <QVBoxLayout>

//! Interval at which the progress reported by the mining thread is polled and
//! shown, in milliseconds. Polling at a fixed rate keeps the amount of GUI work
//! per second constant, no matter how fast the hashes are being computed.
static constexpr int MINE_PROGRESS_INTERVAL_MS{100};

//! How long a single "Mine Block!" attempt hashes for, in milliseconds.
static constexpr int64_t MINE_DURATION_MS{3000};

//! Number of milliseconds between frames of the roulette wheel icon animation.
static constexpr int MINE_ANIMATION_INTERVAL_MS{80};

//! Minimum duration of the roulette wheel icon animation, in milliseconds. The
//! animation always runs for at least this long, even when the mining attempt
//! finishes earlier.
static constexpr int64_t MINE_ANIMATION_MIN_DURATION_MS{3000};

//! Frames of the roulette wheel icon used to animate the spinning wheel and the
//! little white ball that bounces around it. Every frame shows the wheel turned
//! a little further and the ball at a different point on the track, at a
//! slightly different distance from the pockets, so that the ball appears to
//! bounce while the wheel spins.
static const QStringList MINE_ROULETTE_FRAMES{
    QStringLiteral(":/icons/roulette_0"),
    QStringLiteral(":/icons/roulette_1"),
    QStringLiteral(":/icons/roulette_2"),
    QStringLiteral(":/icons/roulette_3"),
    QStringLiteral(":/icons/roulette_4"),
    QStringLiteral(":/icons/roulette_5"),
    QStringLiteral(":/icons/roulette_6"),
    QStringLiteral(":/icons/roulette_7"),
};

//! Plays a fun, casino inspired jingle while the roulette wheel spins.
//!
//! The waveform is synthesized at runtime rather than shipped as a binary audio
//! asset: a bouncy run over an oom-pah-pah accompaniment is all that is needed
//! to suggest the cheerful music of a casino floor.
//!
//! The jingle is as long as the minimum duration of the roulette wheel icon
//! animation, so that it covers the whole animation without having to be
//! repeated.
struct MiningView::SpinJingle
{
    SpinJingle() : m_pcm{Synthesize()}, m_buffer{std::make_unique<QBuffer>(&m_pcm)}
    {
        m_buffer->open(QIODevice::ReadOnly);
    }

    ~SpinJingle() { Stop(); }

    SpinJingle(const SpinJingle&) = delete;
    SpinJingle& operator=(const SpinJingle&) = delete;

    //! Play the jingle, interrupting any playback that is still in progress.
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
    //! Length of the jingle, which matches the minimum duration of the roulette
    //! wheel icon animation.
    static constexpr int DURATION_MS{3000};
    //! How many notes the melody plays, which is also the number of steps that
    //! the jingle is divided into.
    static constexpr int NUM_NOTES{16};
    //! Length of the fade in and of the fade out applied to the jingle, in
    //! milliseconds.
    static constexpr int FADE_MS{20};
    //! Peak amplitude of the synthesized waveform. Deliberately well below the
    //! maximum, so that the jingle sits comfortably next to the wheel.
    static constexpr double AMPLITUDE{0.20};

    static QAudioFormat MakeFormat()
    {
        QAudioFormat format;
        format.setSampleRate(SAMPLE_RATE);
        format.setChannelCount(1);
        format.setSampleFormat(QAudioFormat::Int16);
        return format;
    }

    //! Synthesize the jingle.
    //!
    //! The melody is a bouncy run that climbs and falls, played twice, with the
    //! second repetition climbing higher than the first, so that the jingle
    //! sounds like it is building towards something. Underneath it, an
    //! oom-pah-pah accompaniment - a low bass note followed by two short chord
    //! stabs - gives the run the sway of a carousel organ. Every note is played
    //! with a very short attack and an exponential decay, which is what gives
    //! the jingle the plucked, mechanical character of a casino tune.
    static QByteArray Synthesize()
    {
        constexpr double TWO_PI{6.2831853071795864769};

        // A bouncy run in C major. The second half repeats the first one a step
        // higher, so that the jingle sounds like it is building.
        static const double notes[] = {
            523.25, 659.25, 783.99, 1046.50, 987.77, 783.99, 659.25, 783.99,
            587.33, 739.99, 880.00, 1174.66, 1108.73, 880.00, 739.99, 880.00,
        };
        // The root of the chord that accompanies every group of four notes.
        static const double chords[] = {130.81, 196.00, 164.81, 220.00};

        const size_t num_samples{static_cast<size_t>(SAMPLE_RATE) * DURATION_MS / 1000};
        std::vector<double> samples(num_samples, 0.0);

        // The notes tile the buffer exactly, so that the jingle has no gap at
        // either end and every note starts on a sample boundary.
        for (int note = 0; note < NUM_NOTES; ++note) {
            const double freq{notes[note]};
            const size_t begin{static_cast<size_t>(note) * num_samples / NUM_NOTES};
            const size_t slot{static_cast<size_t>(note + 1) * num_samples / NUM_NOTES - begin};
            // Every note is a little longer than its slot, so that consecutive
            // notes overlap and the run sounds legato rather than staccato.
            const size_t span{slot + slot / 2};
            const size_t attack{slot / 8};
            const size_t fade{slot / 4};

            for (size_t i = 0; i < span && begin + i < num_samples; ++i) {
                const double t{static_cast<double>(i) / SAMPLE_RATE};
                // A very short attack and an exponential decay give every note
                // a bright, plucked character.
                double envelope{std::exp(-4.0 * static_cast<double>(i) / static_cast<double>(span))};
                if (i < attack) envelope *= static_cast<double>(i) / static_cast<double>(attack);
                if (i >= span - fade) envelope *= static_cast<double>(span - i) / static_cast<double>(fade);

                // The main tone, a second and a third harmonic for a brighter
                // timbre, and a fast shimmer as if the note were sparkling.
                const double phase{TWO_PI * freq * t + 0.04 * std::sin(TWO_PI * 6.5 * t)};
                samples[begin + i] += (0.55 * std::sin(phase)
                                       + 0.25 * std::sin(2.0 * phase)
                                       + 0.10 * std::sin(3.0 * phase)) * envelope;
            }

            // The oom-pah-pah accompaniment: a low bass note on the first note
            // of every group of four, and a short stab on the fifth of the
            // chord that follows it on the others.
            const double root{chords[static_cast<size_t>(note / 4) % 4]};
            const bool bass{note % 4 == 0};
            const double accompaniment_freq{bass ? root : root * 1.5};
            const size_t accompaniment_span{bass ? slot * 2 : slot};
            const size_t accompaniment_fade{slot / 4};
            for (size_t i = 0; i < accompaniment_span && begin + i < num_samples; ++i) {
                const double t{static_cast<double>(i) / SAMPLE_RATE};
                double envelope{std::exp(-3.0 * static_cast<double>(i) / static_cast<double>(accompaniment_span))};
                if (i >= accompaniment_span - accompaniment_fade) {
                    envelope *= static_cast<double>(accompaniment_span - i) / static_cast<double>(accompaniment_fade);
                }
                samples[begin + i] += (bass ? 0.35 : 0.18) * envelope
                                      * (std::sin(TWO_PI * accompaniment_freq * t)
                                         + 0.50 * std::sin(TWO_PI * accompaniment_freq * 2.0 * t));
            }
        }

        QByteArray pcm;
        pcm.reserve(static_cast<int>(num_samples * sizeof(int16_t)));
        // Fade the very beginning and the very end in and out, so that the
        // jingle does not start or end with a click.
        const size_t fade_samples{static_cast<size_t>(FADE_MS) * SAMPLE_RATE / 1000};
        for (size_t i = 0; i < num_samples; ++i) {
            double fade{1.0};
            if (i < fade_samples) fade = static_cast<double>(i) / static_cast<double>(fade_samples);
            if (i >= num_samples - fade_samples) {
                fade = std::min(fade, static_cast<double>(num_samples - i) / static_cast<double>(fade_samples));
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

//! Plays the ratchet of the wheel as it comes up to speed.
//!
//! The waveform is synthesized at runtime rather than shipped as a binary audio
//! asset: a train of short, crisp clicks whose interval shrinks steadily until
//! the wheel is up to speed, and which then keeps rattling at that rate for as
//! long as the wheel spins, is all that is needed to suggest a stick flicking
//! over the poles of a turning wheel, the way the pointer of a wheel of fortune
//! does.
//!
//! The ratchet is as long as the minimum duration of the roulette wheel icon
//! animation, so that it covers the whole animation without having to be
//! repeated.
struct MiningView::WheelRatchet
{
    WheelRatchet() : m_pcm{Synthesize()}, m_buffer{std::make_unique<QBuffer>(&m_pcm)}
    {
        m_buffer->open(QIODevice::ReadOnly);
    }

    ~WheelRatchet() { Stop(); }

    WheelRatchet(const WheelRatchet&) = delete;
    WheelRatchet& operator=(const WheelRatchet&) = delete;

    //! Play the ratchet, interrupting any playback that is still in progress.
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
    //! Length of the ratchet, which matches the minimum duration of the
    //! roulette wheel icon animation.
    static constexpr int DURATION_MS{3000};
    //! The interval between two consecutive clicks while the wheel is at rest,
    //! in seconds.
    static constexpr double CLICK_INTERVAL_START_S{0.25};
    //! The interval between two consecutive clicks once the wheel is up to
    //! speed, in seconds. The interval shrinks by the ratio below after every
    //! click, until it reaches this floor.
    static constexpr double CLICK_INTERVAL_END_S{0.05};
    //! The factor by which the interval between two consecutive clicks shrinks
    //! after every click.
    static constexpr double CLICK_INTERVAL_RATIO{0.85};
    //! The pitch of a click while the wheel is at rest, in hertz.
    static constexpr double CLICK_FREQ_START_HZ{900.0};
    //! The pitch of a click once the wheel is up to speed, in hertz. Every
    //! click is pitched a little higher than the one before it, as the wheel
    //! comes up to speed.
    static constexpr double CLICK_FREQ_END_HZ{1500.0};
    //! The ratio of the inharmonic partial of a click to its fundamental. A
    //! ratio that is not a whole number is what gives a click the character of
    //! a stick flicking over a pole rather than of a bell.
    static constexpr double CLICK_PARTIAL_RATIO{2.7};
    //! Length of the attack of every click, in samples. The attack is short
    //! enough that the flick of the stick is not smoothed away.
    static constexpr size_t CLICK_ATTACK_SAMPLES{8};
    //! How fast a click dies away, in units of 1/second.
    static constexpr double CLICK_DECAY{260.0};
    //! Length of the fade out applied to the very end of the ratchet, in
    //! milliseconds.
    static constexpr int FADE_OUT_MS{20};
    //! Peak amplitude of the synthesized waveform. Deliberately well below the
    //! maximum, so that the ratchet sits comfortably underneath the jingle.
    static constexpr double AMPLITUDE{0.18};

    static QAudioFormat MakeFormat()
    {
        QAudioFormat format;
        format.setSampleRate(SAMPLE_RATE);
        format.setChannelCount(1);
        format.setSampleFormat(QAudioFormat::Int16);
        return format;
    }

    //! Synthesize the ratchet.
    //!
    //! The clicks are laid down one after another, and the interval between two
    //! consecutive clicks shrinks by a fixed factor after every one of them,
    //! until it reaches its floor. The ratchet therefore accelerates steadily
    //! while the wheel comes up to speed, and then keeps rattling at a constant
    //! rate for as long as the wheel spins. Every click is a short, crisp burst
    //! that dies away almost immediately, and is pitched a little higher than
    //! the one before it, which is what makes the acceleration audible rather
    //! than merely felt.
    static QByteArray Synthesize()
    {
        constexpr double TWO_PI{6.2831853071795864769};

        const double duration_s{static_cast<double>(DURATION_MS) / 1000.0};
        const size_t num_samples{static_cast<size_t>(SAMPLE_RATE) * DURATION_MS / 1000};
        std::vector<double> samples(num_samples, 0.0);

        // Lay the clicks down one after another. The interval between two
        // consecutive clicks shrinks after every one of them, until it reaches
        // its floor, so that the ratchet accelerates while the wheel comes up
        // to speed and then holds that rate for the rest of the animation.
        double click_time{0.0};
        double click_interval{CLICK_INTERVAL_START_S};
        while (click_time < duration_s) {
            const size_t begin{static_cast<size_t>(click_time * SAMPLE_RATE)};
            const size_t span{static_cast<size_t>(0.020 * SAMPLE_RATE)};
            // The fraction of the way that the wheel has come up to speed,
            // derived from the interval between this click and the next one.
            const double speed{std::clamp(1.0 - (click_interval - CLICK_INTERVAL_END_S)
                                          / (CLICK_INTERVAL_START_S - CLICK_INTERVAL_END_S),
                                          0.0, 1.0)};
            const double freq{CLICK_FREQ_START_HZ + (CLICK_FREQ_END_HZ - CLICK_FREQ_START_HZ) * speed};
            const double volume{0.55 + 0.45 * speed};
            for (size_t i = 0; i < span && begin + i < num_samples; ++i) {
                const double t{static_cast<double>(i) / SAMPLE_RATE};
                // The click dies away almost immediately, which is what gives
                // it its crisp, percussive character.
                double envelope{std::exp(-t * CLICK_DECAY)};
                // A very short attack, so that the flick of the stick is not
                // smoothed away.
                if (i < CLICK_ATTACK_SAMPLES) {
                    envelope *= static_cast<double>(i) / static_cast<double>(CLICK_ATTACK_SAMPLES);
                }
                // The fundamental, and an inharmonic partial on top of it, so
                // that the click sounds like a stick on a pole rather than like
                // a bell.
                samples[begin + i] += volume * envelope
                                      * (std::sin(TWO_PI * freq * t)
                                         + 0.45 * std::sin(TWO_PI * freq * CLICK_PARTIAL_RATIO * t));
            }
            click_time += click_interval;
            click_interval = std::max(click_interval * CLICK_INTERVAL_RATIO, CLICK_INTERVAL_END_S);
        }

        QByteArray pcm;
        pcm.reserve(static_cast<int>(num_samples * sizeof(int16_t)));
        // Fade the very end out, so that the ratchet does not end with a click
        // even when a click is still ringing.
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

MiningView::MiningView(QWidget *parent) :
    QWidget(parent), model(0)
{
    mineButton = new QPushButton(tr("Mine Block!"), this);
    mineButton->setToolTip(tr("Try to mine a block using the computer's CPU"));
    mineButton->setIcon(QIcon(QStringLiteral(":/icons/roulette")));
    mineButton->setIconSize(QSize(96, 96));

    mineAttemptsLabel = new QLabel(tr("Attempts: 0"), this);

    mineLastRollLabel = new QLabel(tr("Last Wheel Spin: never"), this);
    mineLastRollLabel->setToolTip(tr("The date and time of the most recent time the \"Mine Block!\" button was pressed"));

    mineKernelAttemptsLabel = new QLabel(tr("Hashes: 0"), this);
    mineKernelAttemptsLabel->setToolTip(tr("The number of proof-of-work hashes computed across all mining attempts"));

    mineHighestDifficultyLabel = new QLabel(tr("Highest Difficulty: 0"), this);
    mineHighestDifficultyLabel->setToolTip(tr("The highest difficulty achieved across all mining attempts, the percentage of the target difficulty that it represents, and the target difficulty itself"));

    // The same information that the information window shows is reproduced here.
    mineClientVersionLabel = new QLabel(this);
    mineClientUserAgentLabel = new QLabel(this);
    mineDataDirLabel = new QLabel(this);
    mineBlocksDirLabel = new QLabel(this);
    mineStartupTimeLabel = new QLabel(this);
    mineNetworkLabel = new QLabel(this);
    mineConnectionsLabel = new QLabel(this);
    mineBlocksLabel = new QLabel(this);
    mineLastBlockTimeLabel = new QLabel(this);
    mineMempoolTxsLabel = new QLabel(this);
    mineMempoolSizeLabel = new QLabel(this);

    mineProgressBar = new QProgressBar(this);
    mineProgressBar->setRange(0, 1000);
    mineProgressBar->setValue(0);
    // A maximum width only caps the bar: the stretch item in the row below
    // absorbs all the extra space, so the bar would stay at its size hint.
    // A minimum width is what actually makes the bar wider.
    mineProgressBar->setMinimumWidth(600);
    // Allow the bar to grow further when the window is resized.
    mineProgressBar->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    mineProgressBar->setFormat(tr("0.000‰ of target difficulty"));
    mineProgressBar->setToolTip(tr("How close the best hash found so far is to the target, measured in leading zero bits"));

    mineStatusLabel = new QLabel(this);
    mineStatusLabel->setToolTip(tr("The outcome of the most recent mining attempt"));
    mineStatusLabel->hide();

    // The mine button and the progress bar share a row aligned to the left edge
    // of the window.
    QHBoxLayout *mineButtonLayout = new QHBoxLayout();
    mineButtonLayout->setContentsMargins(0,0,0,0);
    mineButtonLayout->addWidget(mineButton);
    mineButtonLayout->addWidget(mineProgressBar);
    mineButtonLayout->addWidget(mineStatusLabel);
    // Give the progress bar all the remaining horizontal space instead of
    // letting a stretch item absorb it.
    mineButtonLayout->setStretchFactor(mineProgressBar, 1);

    // The attempt counter is shown on the row below the mine button.
    QHBoxLayout *mineAttemptsLayout = new QHBoxLayout();
    mineAttemptsLayout->setContentsMargins(0,0,0,0);
    mineAttemptsLayout->addWidget(mineAttemptsLabel);
    mineAttemptsLayout->addStretch(1);

    // The date and time of the most recent attempt is shown on the row below the attempt counter.
    QHBoxLayout *mineLastRollLayout = new QHBoxLayout();
    mineLastRollLayout->setContentsMargins(0,0,0,0);
    mineLastRollLayout->addWidget(mineLastRollLabel);
    mineLastRollLayout->addStretch(1);

    // The number of hashes computed is shown on the row below the attempt counter.
    QHBoxLayout *mineKernelAttemptsLayout = new QHBoxLayout();
    mineKernelAttemptsLayout->setContentsMargins(0,0,0,0);
    mineKernelAttemptsLayout->addWidget(mineKernelAttemptsLabel);
    mineKernelAttemptsLayout->addStretch(1);

    // The highest difficulty achieved is shown on the row below the attempt counter.
    QHBoxLayout *mineHighestDifficultyLayout = new QHBoxLayout();
    mineHighestDifficultyLayout->setContentsMargins(0,0,0,0);
    mineHighestDifficultyLayout->addWidget(mineHighestDifficultyLabel);
    mineHighestDifficultyLayout->addStretch(1);

    QVBoxLayout *vlayout = new QVBoxLayout(this);
    vlayout->setContentsMargins(0,0,0,0);
    vlayout->addLayout(mineButtonLayout);
    vlayout->addLayout(mineAttemptsLayout);
    vlayout->addLayout(mineLastRollLayout);
    vlayout->addLayout(mineKernelAttemptsLayout);
    vlayout->addLayout(mineHighestDifficultyLayout);

    // Every piece of information shown on the information window gets a row of
    // its own, below the mining statistics.
    const auto addInfoRow = [vlayout](QLabel *label) {
        QHBoxLayout *row = new QHBoxLayout();
        row->setContentsMargins(0,0,0,0);
        row->addWidget(label);
        row->addStretch(1);
        vlayout->addLayout(row);
    };
    addInfoRow(mineClientVersionLabel);
    addInfoRow(mineClientUserAgentLabel);
    addInfoRow(mineDataDirLabel);
    addInfoRow(mineBlocksDirLabel);
    addInfoRow(mineStartupTimeLabel);
    addInfoRow(mineNetworkLabel);
    addInfoRow(mineConnectionsLabel);
    addInfoRow(mineBlocksLabel);
    addInfoRow(mineLastBlockTimeLabel);
    addInfoRow(mineMempoolTxsLabel);
    addInfoRow(mineMempoolSizeLabel);

    vlayout->addStretch(1);

    connect(mineButton, &QPushButton::clicked, this, &MiningView::mineBlock);

    // Polls the progress reported by the mining thread at a fixed rate.
    m_progress_timer = new QTimer(this);
    m_progress_timer->setInterval(MINE_PROGRESS_INTERVAL_MS);
    connect(m_progress_timer, &QTimer::timeout, this, &MiningView::pollMineProgress);

    // Drives the roulette wheel icon animation while a mining attempt runs.
    m_animation_timer = new QTimer(this);
    m_animation_timer->setInterval(MINE_ANIMATION_INTERVAL_MS);
    connect(m_animation_timer, &QTimer::timeout, this, &MiningView::advanceMineAnimation);

    // Build the sound effects up front, so that neither the waveform synthesis
    // nor the first use of an audio device happens while the attempt is running.
    m_outcome_sound = std::make_unique<OutcomeSound>();
    m_spin_jingle = std::make_unique<SpinJingle>();
    m_wheel_ratchet = std::make_unique<WheelRatchet>();
}

MiningView::~MiningView()
{
    // The mining thread posts queued events to this object, so it must not
    // outlive it.
    if (m_mine_thread && m_mine_thread->joinable()) m_mine_thread->join();
}

void MiningView::setModel(WalletModel *model)
{
    this->model = model;
}

void MiningView::setClientModel(ClientModel *_clientModel)
{
    clientModel = _clientModel;

    // The reproduced information is deliberately not refreshed automatically,
    // and is not shown at all until the first mining attempt has finished.
    // Every press of the "Mine Block!" button refreshes it exactly once, so
    // that the numbers only ever change as a result of an attempt.
}

void MiningView::updateSystemInfo()
{
    // Nothing can be shown until the client model is available.
    if (!clientModel) return;

    // The mining thread holds cs_main for the duration of its search, and the
    // block and mempool values below are read under cs_main and the mempool
    // lock. Reading them from the GUI thread would block it until the mining
    // thread releases those locks. Refresh them only when no attempt is running.
    if (m_mining) return;

    mineClientVersionLabel->setText(tr("Client Version: %1").arg(clientModel->formatFullVersion()));
    mineClientUserAgentLabel->setText(tr("User Agent: %1").arg(clientModel->formatSubVersion()));
    mineDataDirLabel->setText(tr("Data Directory: %1").arg(clientModel->dataDir()));
    mineBlocksDirLabel->setText(tr("Blocks Directory: %1").arg(clientModel->blocksDir()));
    mineStartupTimeLabel->setText(tr("Startup Time: %1").arg(clientModel->formatClientStartupTime()));
    mineNetworkLabel->setText(tr("Network: %1").arg(QString::fromStdString(Params().NetworkIDString())));

    QString connections = QString::number(clientModel->getNumConnections()) + " (";
    connections += tr("In:") + " " + QString::number(clientModel->getNumConnections(CONNECTIONS_IN)) + " / ";
    connections += tr("Out:") + " " + QString::number(clientModel->getNumConnections(CONNECTIONS_OUT)) + ")";
    if (!clientModel->node().getNetworkActive()) {
        connections += " (" + tr("Network activity disabled") + ")";
    }
    mineConnectionsLabel->setText(tr("Connections: %1").arg(connections));

    interfaces::Node& node{clientModel->node()};
    mineBlocksLabel->setText(tr("Blocks: %1").arg(node.getNumBlocks()));
    mineLastBlockTimeLabel->setText(tr("Last Block Time: %1")
                                        .arg(GUIUtil::dateTimeStr(QDateTime::fromSecsSinceEpoch(node.getLastBlockTime()).toLocalTime())));

    mineMempoolTxsLabel->setText(tr("Mempool Tx Count: %1").arg(node.getMempoolSize()));

    const size_t mempool_size{node.getMempoolDynamicUsage()};
    QString mempool_size_str;
    if (mempool_size < 1000000) {
        mempool_size_str = tr("%1 kB").arg(mempool_size / 1000.0, 0, 'f', 2);
    } else {
        mempool_size_str = tr("%1 MB").arg(mempool_size / 1000000.0, 0, 'f', 2);
    }
    mineMempoolSizeLabel->setText(tr("Mempool Size: %1").arg(mempool_size_str));
}

void MiningView::clearSystemInfo()
{
    for (QLabel* label : {mineClientVersionLabel, mineClientUserAgentLabel, mineDataDirLabel,
                          mineBlocksDirLabel, mineStartupTimeLabel, mineNetworkLabel,
                          mineConnectionsLabel, mineBlocksLabel, mineLastBlockTimeLabel,
                          mineMempoolTxsLabel, mineMempoolSizeLabel}) {
        label->clear();
    }
}

void MiningView::mineBlock()
{
    if (!model) return;
    // Ignore clicks while a mining attempt is already running.
    if (m_mining.exchange(true)) return;

    auto wallet{model->wallet().getWallet()};
    if (!wallet) {
        m_mining = false;
        QMessageBox::warning(this, tr("Mine Block"), tr("No wallet is available."));
        return;
    }

    if (wallet->IsLocked()) {
        m_mining = false;
        QMessageBox::warning(this, tr("Mine Block"), tr("The wallet must be unlocked to mine a block."));
        return;
    }

    // The mining thread outlives this function, so capture a pointer to the
    // chainstate manager rather than a reference to this local variable.
    ChainstateManager* chainman{&model->node().chainman()};

    // The block reward is paid to a freshly generated address of the wallet.
    auto op_dest{wallet->GetNewDestination(model->wallet().getDefaultAddressType(), "miner")};
    if (!op_dest) {
        m_mining = false;
        QMessageBox::warning(this, tr("Mine Block"), tr("Could not generate a reward address."));
        return;
    }
    const CScript coinbase_script{GetScriptForDestination(*op_dest)};

    // Clear the reproduced system information while the attempt is running, so
    // that the page is not cluttered with numbers that are about to change.
    clearSystemInfo();

    mineButton->setEnabled(false);
    m_mine_result.reset();
    // Count every press of the button, whether or not the attempt succeeds.
    ++m_mine_attempts;
    mineAttemptsLabel->setText(tr("Attempts: %1").arg(m_mine_attempts));
    // Record when the button was last pressed, so that the user can see how long
    // it has been since the last attempt. The date and time are shown in the
    // conventional "Fri Dec 18 17:11:00 2026" format, rather than the locale
    // dependent one used elsewhere, so that it reads the same way as the
    // timestamps of the block chain itself.
    mineLastRollLabel->setText(tr("Last Wheel Spin: %1")
                                   .arg(QDateTime::currentDateTime().toString(QStringLiteral("ddd MMM d HH:mm:ss yyyy"))));
    m_progress_attempts = 0;
    m_progress_best_leading_zero_bits = 0;
    m_progress_target_leading_zero_bits = 0;
    m_progress_target_difficulty = 0;
    updateMineKernelAttempts(0);
    updateMineHighestDifficulty();
    updateMineProgress();
    setMineStatusIcon(QStringLiteral(":/icons/mint_pending"), tr("Mining…"));
    startMineAnimation();

    // Destroying a joinable std::thread calls std::terminate(). The previous
    // attempt queues its completion event as its last statement, so the GUI can
    // receive it before the worker thread has actually exited and stopped being
    // joinable. Reap the old thread here, before it is replaced.
    if (m_mine_thread && m_mine_thread->joinable()) m_mine_thread->join();

    // Hash with one thread per core, minus the one that is left free for the
    // GUI, and with at least one thread so that a single core processor still
    // mines at all.
    const int num_cores{std::max(1, GetNumCores())};
    const unsigned int num_threads{static_cast<unsigned int>(num_cores > 1 ? num_cores - 1 : 1)};

    // Run the mining attempt on a background thread so that the GUI stays
    // responsive. Progress is reported back through queued invocations.
    m_mine_thread = std::make_unique<std::thread>([this, chainman, coinbase_script, num_threads]() {
        node::MiningStats stats;
        // The hash counter advances millions of times per second, and posting a
        // queued invocation for every update would saturate the GUI thread.
        // Store the latest values instead, and let the GUI poll them at a fixed
        // rate; anything the GUI has not yet seen is simply superseded.
        stats.progress_callback = [this](const node::MiningStats& s) {
            m_progress_attempts = static_cast<quint64>(s.attempts);
            m_progress_best_leading_zero_bits = s.best_leading_zero_bits;
            m_progress_target_leading_zero_bits = s.target_leading_zero_bits;
            m_progress_target_difficulty = s.target_difficulty;
        };

        const bool mined{node::MineBlockForDuration(*chainman, std::chrono::milliseconds{MINE_DURATION_MS},
                                                    coinbase_script, &stats, num_threads)};

        // Pass the definitive statistics along with the result, so that the
        // progress bar and the difficulty labels show the values that were
        // reached at the end of the search, even if the last progress
        // notification had not been polled yet.
        QMetaObject::invokeMethod(this, "mineFinished", Qt::QueuedConnection,
                                  Q_ARG(bool, mined),
                                  Q_ARG(quint64, static_cast<quint64>(stats.attempts)),
                                  Q_ARG(quint32, stats.best_leading_zero_bits),
                                  Q_ARG(quint32, stats.target_leading_zero_bits),
                                  Q_ARG(double, stats.target_difficulty));
    });

    m_progress_timer->start();
}

void MiningView::updateMineProgress()
{
    const uint32_t target_bits{m_progress_target_leading_zero_bits.load()};
    const uint32_t best_bits{m_progress_best_leading_zero_bits.load()};
    const double fraction{target_bits > 0 ? static_cast<double>(best_bits) / static_cast<double>(target_bits) : 0};
    mineProgressBar->setValue(std::clamp<int64_t>(static_cast<int64_t>(fraction * 1000), 0, 1000));
    // setFormat() forces a relayout of the bar, so only call it when the text
    // actually changes.
    const QString format{tr("%1‰ of target difficulty").arg(fraction * 100, 0, 'f', 3)};
    if (mineProgressBar->format() != format) mineProgressBar->setFormat(format);
}

void MiningView::updateMineKernelAttempts(quint64 attempts)
{
    mineKernelAttemptsLabel->setText(tr("Hashes: %1").arg(attempts));
}

void MiningView::updateMineHighestDifficulty()
{
    const uint32_t target_bits{m_progress_target_leading_zero_bits.load()};
    const uint32_t best_bits{m_progress_best_leading_zero_bits.load()};
    const double target_difficulty{m_progress_target_difficulty.load()};
    // The progress bar reports how far the best hash found is towards the
    // target, measured in leading zero bits. Report the difficulty using that
    // very same fraction, so that the label and the bar always agree.
    const double fraction{target_bits > 0 ? static_cast<double>(best_bits) / static_cast<double>(target_bits) : 0};
    const double difficulty{target_difficulty * fraction};
    if (difficulty > m_highest_difficulty) {
        m_highest_difficulty = difficulty;
        m_highest_difficulty_fraction = fraction;
    }
    mineHighestDifficultyLabel->setText(tr("Highest Difficulty: %1 (%2% of target %3)")
                                            .arg(m_highest_difficulty, 0, 'g', 6)
                                            .arg(m_highest_difficulty_fraction * 100, 0, 'f', 3)
                                            .arg(target_difficulty, 0, 'g', 6));
}

void MiningView::pollMineProgress()
{
    if (!m_mining) {
        m_progress_timer->stop();
        return;
    }
    updateMineKernelAttempts(m_progress_attempts.load());
    updateMineHighestDifficulty();
    updateMineProgress();
}

void MiningView::mineFinished(bool mined, quint64 attempts, quint32 best_leading_zero_bits, quint32 target_leading_zero_bits, double target_difficulty)
{
    // Adopt the statistics reported by the mining thread, which supersede
    // whatever the progress timer last polled.
    m_progress_attempts = attempts;
    m_progress_best_leading_zero_bits = best_leading_zero_bits;
    m_progress_target_leading_zero_bits = target_leading_zero_bits;
    m_progress_target_difficulty = target_difficulty;

    updateMineKernelAttempts(attempts);
    updateMineHighestDifficulty();
    updateMineProgress();

    m_mining = false;

    // The result icon must stay as the pending question mark until the
    // animation has run for its full duration and the button is enabled again,
    // so remember the outcome instead of showing it right away.
    m_mine_result = mined;
    const QString summary{tr("Attempts: %1\nHashes computed: %2\nHighest difficulty achieved: %3 (%4% of target %5)")
                              .arg(m_mine_attempts)
                              .arg(attempts)
                              .arg(m_highest_difficulty, 0, 'g', 6)
                              .arg(m_highest_difficulty_fraction * 100, 0, 'f', 3)
                              .arg(target_difficulty, 0, 'g', 6)};
    m_mine_result_tooltip = (mined ? tr("A block was mined.\n") : tr("No block could be mined.\n")) + summary;

    updateMineButtonEnabled();
}

void MiningView::setMineStatusIcon(const QString& icon_name, const QString& tooltip)
{
    mineStatusLabel->setPixmap(QIcon(icon_name).pixmap(32, 32));
    if (!tooltip.isEmpty()) mineStatusLabel->setToolTip(tooltip);
    mineStatusLabel->show();
}

void MiningView::setMineIconFrame(const QString& frame)
{
    // Rasterizing an SVG on every animation frame is expensive, so cache the
    // icon of every frame that is ever shown.
    auto cached{m_icon_cache.constFind(frame)};
    if (cached == m_icon_cache.constEnd()) {
        cached = m_icon_cache.insert(frame, QIcon(frame));
    }
    mineButton->setIcon(*cached);
}

void MiningView::startMineAnimation()
{
    // Spin the wheel and let the little white ball bounce around it until the
    // minimum animation duration has elapsed.
    m_animation_frames = MINE_ROULETTE_FRAMES;
    m_animation_frame = 0;
    m_animation_complete = false;
    m_animation_start = std::chrono::steady_clock::now();
    setMineIconFrame(m_animation_frames.at(m_animation_frame));
    m_animation_timer->start();

    // A previous attempt may still be sounding its outcome.
    if (m_outcome_sound) m_outcome_sound->Stop();

    // Play a cheerful casino jingle over the top of the wheel, for as long as
    // the animation runs.
    if (!m_spin_jingle) m_spin_jingle = std::make_unique<SpinJingle>();
    m_spin_jingle->Play();

    // Rattle the stick over the poles of the wheel as it comes up to speed.
    if (!m_wheel_ratchet) m_wheel_ratchet = std::make_unique<WheelRatchet>();
    m_wheel_ratchet->Play();
}

void MiningView::advanceMineAnimation()
{
    ++m_animation_frame;
    if (m_animation_frame >= static_cast<int>(m_animation_frames.size())) {
        m_animation_frame = 0;
    }

    // The animation must run for at least MINE_ANIMATION_MIN_DURATION_MS, so
    // keep the wheel spinning until then.
    if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_animation_start).count() >= MINE_ANIMATION_MIN_DURATION_MS) {
        // The animation has run for its full duration. Stop it, but leave the
        // button disabled if the mining attempt is still running.
        stopMineAnimation();
        updateMineButtonEnabled();
        return;
    }

    setMineIconFrame(m_animation_frames.at(m_animation_frame));
}

void MiningView::stopMineAnimation()
{
    m_animation_timer->stop();
    m_animation_complete = true;
    if (m_spin_jingle) m_spin_jingle->Stop();
    if (m_wheel_ratchet) m_wheel_ratchet->Stop();
    setMineIconFrame(QStringLiteral(":/icons/roulette"));
}

void MiningView::updateMineButtonEnabled()
{
    // Keep the button disabled until the mining attempt has finished and the
    // animation has run for its full duration.
    if (m_mining || !m_animation_complete || !m_mine_result.has_value()) return;

    stopMineAnimation();

    // Reveal the outcome of the mining attempt only now, so that the status
    // icon stays as the pending question mark for the whole animation.
    const bool mined{m_mine_result.value()};
    setMineStatusIcon(mined ? QStringLiteral(":/icons/mint_success")
                            : QStringLiteral(":/icons/mint_failed"),
                      m_mine_result_tooltip);
    m_mine_result.reset();

    // Sound the outcome of the attempt: the disappointment of having come up
    // empty, or the happiness of having produced a block.
    if (!m_outcome_sound) m_outcome_sound = std::make_unique<OutcomeSound>();
    m_outcome_sound->Play(mined ? OutcomeSound::Outcome::Success : OutcomeSound::Outcome::Failure);

    // Refresh the reproduced information window contents once, now that the
    // attempt has finished. This is the only place they are refreshed, so the
    // numbers only ever change as a result of a mining attempt.
    updateSystemInfo();

    mineButton->setEnabled(true);
}
