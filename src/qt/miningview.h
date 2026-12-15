// Copyright (c) 2012-2025 The Peercoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef PEERCOIN_QT_MININGVIEW_H
#define PEERCOIN_QT_MININGVIEW_H

#include <qt/mintingview.h>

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

/** Widget that mines blocks using the computer's CPU.
 *
 * This is the proof-of-work counterpart of MintingView: it shows the same
 * statistics and the same information as the information window, but its main
 * button hashes for a fixed amount of time instead of searching for a
 * proof-of-stake kernel.
 */
class MiningView : public QWidget
{
    Q_OBJECT
public:
    explicit MiningView(QWidget *parent = 0);
    ~MiningView();

    void setModel(WalletModel *model);
    //! Set the client model, used to show the same information as the
    //! information window on the mining page.
    void setClientModel(ClientModel *clientModel);

private:
    WalletModel *model{nullptr};
    //! The client model, used to reproduce the information window's contents.
    ClientModel *clientModel{nullptr};
    QPushButton *mineButton{nullptr};
    QLabel *mineAttemptsLabel{nullptr};
    //! Label showing the date and time of the most recent "Mine Block!" click.
    QLabel *mineLastRollLabel{nullptr};
    //! Label showing the number of proof-of-work hashes computed across all mining attempts.
    QLabel *mineKernelAttemptsLabel{nullptr};
    //! Label showing the highest difficulty achieved across all mining attempts.
    QLabel *mineHighestDifficultyLabel{nullptr};
    //! Labels reproducing the information shown on the information window.
    QLabel *mineClientVersionLabel{nullptr};
    QLabel *mineClientUserAgentLabel{nullptr};
    QLabel *mineDataDirLabel{nullptr};
    QLabel *mineBlocksDirLabel{nullptr};
    QLabel *mineStartupTimeLabel{nullptr};
    QLabel *mineNetworkLabel{nullptr};
    QLabel *mineConnectionsLabel{nullptr};
    QLabel *mineBlocksLabel{nullptr};
    QLabel *mineLastBlockTimeLabel{nullptr};
    QLabel *mineMempoolTxsLabel{nullptr};
    QLabel *mineMempoolSizeLabel{nullptr};
    QProgressBar *mineProgressBar{nullptr};
    //! Icon showing the outcome of the current or most recent mining attempt.
    QLabel *mineStatusLabel{nullptr};

    //! The background thread running the current mining attempt, if any.
    std::unique_ptr<std::thread> m_mine_thread;
    //! Whether a mining attempt is currently in progress.
    std::atomic<bool> m_mining{false};
    //! Number of times the "Mine Block!" button has been pressed.
    unsigned int m_mine_attempts{0};
    //! The highest difficulty achieved across all mining attempts.
    double m_highest_difficulty{0};
    //! The highest difficulty achieved, expressed as a fraction of the target
    //! difficulty that was in effect when it was achieved.
    double m_highest_difficulty_fraction{0};
    //! The most recent progress reported by the mining thread. The mining
    //! thread writes these, and the GUI reads them at a fixed rate, so that the
    //! amount of GUI work does not depend on how fast the hashes are going.
    std::atomic<quint64> m_progress_attempts{0};
    std::atomic<uint32_t> m_progress_best_leading_zero_bits{0};
    std::atomic<uint32_t> m_progress_target_leading_zero_bits{0};
    std::atomic<double> m_progress_target_difficulty{0};
    //! Timer that polls the progress reported by the mining thread.
    QTimer* m_progress_timer{nullptr};
    //! Timer driving the roulette wheel icon animation.
    QTimer* m_animation_timer{nullptr};
    //! The frames of the roulette wheel icon that are currently shown, in order.
    QStringList m_animation_frames;
    //! Index of the frame currently shown within m_animation_frames.
    int m_animation_frame{0};
    //! When the current animation started, used to enforce the minimum animation duration.
    std::chrono::steady_clock::time_point m_animation_start{};
    //! Whether the roulette wheel animation has run for its full duration.
    bool m_animation_complete{false};
    //! The outcome of the mining attempt that finished while the animation was
    //! still running. It is only revealed once the button is enabled again.
    std::optional<bool> m_mine_result;
    //! The tooltip describing the outcome stored in m_mine_result.
    QString m_mine_result_tooltip;
    //! Cache of the roulette wheel icon frames, so that the animation does not
    //! have to rasterize an SVG on every frame.
    QHash<QString, QIcon> m_icon_cache;
    //! Plays the short melodies that accompany the outcome of a mining attempt.
    std::unique_ptr<OutcomeSound> m_outcome_sound;
    //! Plays a fun, casino inspired jingle while the roulette wheel spins.
    //! Defined in the .cpp so that the audio backend does not leak into this
    //! header.
    struct SpinJingle;
    std::unique_ptr<SpinJingle> m_spin_jingle;
    //! Plays the ratchet of the stick flicking over the poles of the wheel as
    //! the wheel comes up to speed. Defined in the .cpp so that the audio
    //! backend does not leak into this header.
    struct WheelRatchet;
    std::unique_ptr<WheelRatchet> m_wheel_ratchet;

    void updateMineProgress();
    //! Update the "Hashes:" label with the number of hashes computed so far.
    void updateMineKernelAttempts(quint64 attempts);
    //! Update the "Highest Difficulty:" label with the highest difficulty
    //! achieved so far, together with the target difficulty it is compared to.
    void updateMineHighestDifficulty();
    //! Refresh the labels reproducing the information shown on the information
    //! window. Does nothing until a client model has been set.
    void updateSystemInfo();
    //! Clear the labels reproducing the information shown on the information
    //! window, so that they do not clutter the page while an attempt is running.
    void clearSystemInfo();
    //! Show the mining status icon, optionally with a tooltip describing the outcome.
    void setMineStatusIcon(const QString& icon_name, const QString& tooltip = QString());
    //! Show the given frame of the roulette wheel icon on the mine button.
    void setMineIconFrame(const QString& frame);
    //! Animate the roulette wheel icon while a mining attempt is running.
    void startMineAnimation();
    //! Stop animating the roulette wheel icon and show its idle frame.
    void stopMineAnimation();
    //! Enable the mine button and reveal the mining result once the mining
    //! attempt has finished and the animation has run for its full duration.
    void updateMineButtonEnabled();

private Q_SLOTS:
    void mineFinished(bool mined, quint64 attempts, quint32 best_leading_zero_bits, quint32 target_leading_zero_bits, double target_difficulty);
    //! Poll the progress reported by the mining thread and refresh the labels.
    void pollMineProgress();
    //! Advance the roulette wheel icon animation to its next frame.
    void advanceMineAnimation();

public Q_SLOTS:
    void mineBlock();
};

#endif // PEERCOIN_QT_MININGVIEW_H
