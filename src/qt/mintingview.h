// Copyright (c) 2012-2025 The Peercoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef PEERCOIN_QT_MINTINGVIEW_H
#define PEERCOIN_QT_MINTINGVIEW_H

#include <QWidget>

#include <QHash>
#include <QIcon>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <thread>

class ClientModel;
class WalletModel;


QT_BEGIN_NAMESPACE
class QPushButton;
class QLabel;
class QProgressBar;
class QTimer;
QT_END_NAMESPACE

//! Plays the short melodies that accompany the outcome of a minting or mining
//! attempt: a descending one when no block was produced, and an ascending one
//! when a block was.
//!
//! The waveforms are synthesized at runtime rather than shipped as binary audio
//! assets, and the audio backend is deliberately kept out of this header, so
//! that including it does not drag the audio backend into every translation
//! unit that wants to sound the outcome of an attempt.
class OutcomeSound
{
public:
    enum class Outcome {
        //! No block was produced by the attempt.
        Failure,
        //! A block was produced by the attempt.
        Success,
    };

    OutcomeSound();
    ~OutcomeSound();

    OutcomeSound(const OutcomeSound&) = delete;
    OutcomeSound& operator=(const OutcomeSound&) = delete;

    //! Play the melody belonging to the given outcome, interrupting any
    //! playback that is still in progress.
    void Play(Outcome outcome);

    //! Stop any playback that is still in progress.
    void Stop();

private:
    class Impl;
    std::unique_ptr<Impl> m_impl;
};

class MintingView : public QWidget
{
    Q_OBJECT
public:
    explicit MintingView(QWidget *parent = 0);
    ~MintingView();

    //! Initialize the audio backend, so that the first minting attempt does not
    //! have to pay the cost of opening an audio output device.
    //!
    //! Called from BitcoinApplication::baseInitialize(), so that the cost is
    //! paid during start up rather than during a minting attempt.
    static void warmUpAudio();

    void setModel(WalletModel *model);
    //! Set the client model, used to show the same information as the
    //! information window on the minting page.
    void setClientModel(ClientModel *clientModel);

private:
    WalletModel *model{nullptr};
    //! The client model, used to reproduce the information window's contents.
    ClientModel *clientModel{nullptr};
    QPushButton *mintButton{nullptr};
    QLabel *mintAttemptsLabel{nullptr};
    //! Label showing the date and time of the most recent "Mint Block!" click.
    QLabel *mintLastRollLabel{nullptr};
    //! Label showing the number of proof-of-stake kernel hashes computed across all minting attempts.
    QLabel *mintKernelAttemptsLabel{nullptr};
    //! Label showing the highest difficulty achieved across all minting attempts.
    QLabel *mintHighestDifficultyLabel{nullptr};
    //! Labels reproducing the information shown on the information window.
    QLabel *mintClientVersionLabel{nullptr};
    QLabel *mintClientUserAgentLabel{nullptr};
    QLabel *mintDataDirLabel{nullptr};
    QLabel *mintBlocksDirLabel{nullptr};
    QLabel *mintStartupTimeLabel{nullptr};
    QLabel *mintNetworkLabel{nullptr};
    QLabel *mintConnectionsLabel{nullptr};
    QLabel *mintBlocksLabel{nullptr};
    QLabel *mintLastBlockTimeLabel{nullptr};
    QLabel *mintMempoolTxsLabel{nullptr};
    QLabel *mintMempoolSizeLabel{nullptr};
    QProgressBar *mintProgressBar{nullptr};
    //! Icon showing the outcome of the current or most recent minting attempt.
    QLabel *mintStatusLabel{nullptr};

    //! The background thread running the current minting attempt, if any.
    std::unique_ptr<std::thread> m_mint_thread;
    //! Whether a minting attempt is currently in progress.
    std::atomic<bool> m_minting{false};
    //! Number of times the "Mint Block!" button has been pressed.
    unsigned int m_mint_attempts{0};
    //! The highest difficulty achieved across all minting attempts.
    double m_highest_difficulty{0};
    //! The highest difficulty achieved, expressed as a fraction of the target
    //! difficulty that was in effect when it was achieved.
    double m_highest_difficulty_fraction{0};
    //! Timer driving the slot machine icon animation.
    QTimer* m_animation_timer{nullptr};
    //! The frames of the slot machine icon that are currently shown, in order.
    QStringList m_animation_frames;
    //! Index of the frame currently shown within m_animation_frames.
    int m_animation_frame{0};
    //! Whether the lever has been pulled back up and only the coin wheels keep spinning.
    bool m_animation_spinning{false};
    //! When the current animation started, used to enforce the minimum animation duration.
    std::chrono::steady_clock::time_point m_animation_start{};
    //! Whether the slot machine animation has run for its full duration.
    bool m_animation_complete{false};
    //! The outcome of the minting attempt that finished while the animation was
    //! still running. It is only revealed once the button is enabled again.
    std::optional<bool> m_mint_result;
    //! The tooltip describing the outcome stored in m_mint_result.
    QString m_mint_result_tooltip;
    //! The most recent progress reported by the minting thread. The minting
    //! thread writes these, and the GUI reads them at a fixed rate, so that the
    //! amount of GUI work does not depend on how fast the hashes are going.
    std::atomic<quint64> m_progress_attempts{0};
    std::atomic<double> m_progress_max_difficulty{0};
    std::atomic<double> m_progress_target_difficulty{0};
    //! Timer that polls the progress reported by the minting thread.
    QTimer* m_progress_timer{nullptr};
    //! Cache of the slot machine icon frames, so that the animation does not
    //! have to rasterize an SVG on every frame.
    QHash<QString, QIcon> m_icon_cache;
    //! Plays the mechanical lever pull sound while the lever animation plays.
    //! Defined in the .cpp so that the audio backend does not leak into this
    //! header.
    struct LeverSound;
    std::unique_ptr<LeverSound> m_lever_sound;
    //! Plays a repeating slot machine melody while the reels are spinning.
    //! Defined in the .cpp so that the audio backend does not leak into this
    //! header.
    struct SpinMusic;
    std::unique_ptr<SpinMusic> m_spin_music;
    //! Plays the short melodies that accompany the outcome of a minting attempt.
    std::unique_ptr<OutcomeSound> m_outcome_sound;

    void updateMintProgress(double max_difficulty, double target_difficulty);
    //! Update the "Kernel Hashes:" label with the number of kernel hashes computed so far.
    void updateMintKernelAttempts(quint64 attempts);
    //! Update the "Highest Difficulty:" label with the highest difficulty achieved so far,
    //! together with the target difficulty it should be compared against.
    void updateMintHighestDifficulty(double difficulty, double target_difficulty);
    //! Refresh the labels reproducing the information shown on the information
    //! window. Does nothing until a client model has been set.
    void updateSystemInfo();
    //! Clear the labels reproducing the information shown on the information
    //! window, so that they do not clutter the page while an attempt is running.
    void clearSystemInfo();
    //! Show the minting status icon, optionally with a tooltip describing the outcome.
    void setMintStatusIcon(const QString& icon_name, const QString& tooltip = QString());
    //! Show the given frame of the slot machine icon on the mint button.
    void setMintIconFrame(const QString& frame);
    //! Animate the slot machine icon while a minting attempt is running.
    void startMintAnimation();
    //! Stop animating the slot machine icon and show its idle frame.
    void stopMintAnimation();
    //! Enable the mint button and reveal the minting result once the minting
    //! attempt has finished and the animation has run for its full duration.
    void updateMintButtonEnabled();

private Q_SLOTS:
    void mintFinished(bool minted, quint64 attempts, double max_difficulty, double target_difficulty);
    //! Advance the slot machine icon animation to its next frame.
    void advanceMintAnimation();
    //! Poll the progress reported by the minting thread and refresh the labels.
    void pollMintProgress();

Q_SIGNALS:

public Q_SLOTS:
    void mintBlock();
};

#endif // PEERCOIN_QT_MINTINGVIEW_H
