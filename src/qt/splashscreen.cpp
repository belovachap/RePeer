#include <qt/splashscreen.h>

#include <clientversion.h>
#include <interfaces/handler.h>
#include <interfaces/node.h>
#include <interfaces/wallet.h>
#include <qt/guiutil.h>
#include <qt/networkstyle.h>
#include <qt/walletmodel.h>
#include <util/system.h>
#include <util/translation.h>

#include <functional>

#include <QApplication>
#include <QCloseEvent>
#include <QIcon>
#include <QPainter>
#include <QRadialGradient>
#include <QScreen>


SplashScreen::SplashScreen(const NetworkStyle* networkStyle)
    : QWidget()
{
    int paddingTop              = 55;
    int titleVersionVSpace      = 35;
    float devicePixelRatio      = 1.0;
    devicePixelRatio = static_cast<QGuiApplication*>(QCoreApplication::instance())->devicePixelRatio();

    QString titleText       = PACKAGE_NAME;
    QString versionText     = QString("Version %1").arg(QString::fromStdString(FormatFullVersion()));

    QString font            = QApplication::font().toString();

    QSize splashSize(480*devicePixelRatio, 160*devicePixelRatio);
    pixmap = QPixmap(splashSize);

    // change to HiDPI if it makes sense
    pixmap.setDevicePixelRatio(devicePixelRatio);

    QPainter pixPaint(&pixmap);
    pixPaint.setPen(QColor(0,0,0));

    // draw a slightly radial gradient
    QRadialGradient gradient(QPoint(0,0), splashSize.width()/devicePixelRatio);
    gradient.setColorAt(0, Qt::white);
    gradient.setColorAt(1, QColor(247,247,247));
    QRect rGradient(QPoint(0,0), splashSize);
    pixPaint.fillRect(rGradient, gradient);

    pixPaint.setFont(QFont(font, 33));
    QFontMetrics fm = pixPaint.fontMetrics();
    int titleTextWidth = GUIUtil::TextWidth(fm, titleText);
    const int titleLeft = (pixmap.width() / 2) / devicePixelRatio - (titleTextWidth / 2);
    pixPaint.drawText(titleLeft, paddingTop, titleText);

    // The vertical extent of the title text, used to centre the card suits
    // that flank it. This has to be captured before the font is changed below.
    const int titleTop = paddingTop - fm.ascent();
    const int titleHeight = fm.ascent() + fm.descent();

    pixPaint.setFont(QFont(font, 15));
    fm = pixPaint.fontMetrics();

    // A small, pixel-art dumbo octopus sits between a pair of parentheses that
    // follow the version number. The parentheses are laid out as part of the
    // version text, so that the whole line - version number, icon and closing
    // parenthesis - is measured and centred as a single unit, and so that the
    // icon is placed in the gap between the two parentheses rather than on top
    // of the text.
    constexpr int dumboSize{20};
    constexpr int dumboSpacing{4};
    const QString versionPrefix{versionText + QStringLiteral(" (")};
    const int versionPrefixWidth{GUIUtil::TextWidth(fm, versionPrefix)};
    const int closeParenWidth{GUIUtil::TextWidth(fm, QStringLiteral(")"))};
    const int versionTotalWidth{versionPrefixWidth + 2 * dumboSpacing + dumboSize + closeParenWidth};
    const int versionBaseline{paddingTop + titleVersionVSpace};
    const int versionLeft{static_cast<int>((pixmap.width() / 2) / devicePixelRatio) - (versionTotalWidth / 2)};
    pixPaint.drawText(versionLeft, versionBaseline, versionPrefix);

    const int dumboLeft{versionLeft + versionPrefixWidth + dumboSpacing};
    const int dumboTop{versionBaseline - fm.ascent() + (fm.ascent() + fm.descent() - dumboSize) / 2};
    QIcon(QStringLiteral(":/icons/dumbo_octopus")).paint(&pixPaint,
        QRect(dumboLeft, dumboTop, dumboSize, dumboSize));
    pixPaint.drawText(dumboLeft + dumboSize + dumboSpacing, versionBaseline, QStringLiteral(")"));

    // Draw the club and the heart to the left of the title, and the diamond
    // and the spade to its right, so that the title is framed by the four
    // suits of a deck of cards. The suit closest to the title is the one that
    // is drawn first, and the other one is placed further outwards.
    static const char* const left_suit_icons[] = {
        ":/icons/suit_club",
        ":/icons/suit_heart",
    };
    static const char* const right_suit_icons[] = {
        ":/icons/suit_diamond",
        ":/icons/suit_spade",
    };
    constexpr int suit_size{28};
    constexpr int suit_spacing{34};
    constexpr int suit_margin{10};
    const int suits_top{titleTop + (titleHeight - suit_size) / 2};
    for (int i = 0; i < 2; ++i) {
        const int x{titleLeft - suit_margin - suit_size - (1 - i) * suit_spacing};
        QIcon(left_suit_icons[i]).paint(&pixPaint, QRect(x, suits_top, suit_size, suit_size));
    }
    const int titleRight{titleLeft + titleTextWidth};
    for (int i = 0; i < 2; ++i) {
        const int x{titleRight + suit_margin + i * suit_spacing};
        QIcon(right_suit_icons[i]).paint(&pixPaint, QRect(x, suits_top, suit_size, suit_size));
    }

    pixPaint.end();

    // Set window title
    setWindowTitle(titleText);

    // Resize window and move to center of desktop, disallow resizing
    QRect r(QPoint(), QSize(pixmap.size().width()/devicePixelRatio,pixmap.size().height()/devicePixelRatio));
    resize(r.size());
    setFixedSize(r.size());
    move(QGuiApplication::primaryScreen()->geometry().center() - r.center());

    installEventFilter(this);

    GUIUtil::handleCloseWindowShortcut(this);
}

SplashScreen::~SplashScreen()
{
    if (m_node) unsubscribeFromCoreSignals();
}

void SplashScreen::setNode(interfaces::Node& node)
{
    assert(!m_node);
    m_node = &node;
    subscribeToCoreSignals();
    if (m_shutdown) m_node->startShutdown();
}

void SplashScreen::shutdown()
{
    m_shutdown = true;
    if (m_node) m_node->startShutdown();
}

bool SplashScreen::eventFilter(QObject * obj, QEvent * ev) {
    if (ev->type() == QEvent::KeyPress) {
        QKeyEvent *keyEvent = static_cast<QKeyEvent *>(ev);
        if (keyEvent->key() == Qt::Key_Q) {
            shutdown();
        }
    }
    return QObject::eventFilter(obj, ev);
}

static void InitMessage(SplashScreen *splash, const std::string &message)
{
    bool invoked = QMetaObject::invokeMethod(splash, "showMessage",
        Qt::QueuedConnection,
        Q_ARG(QString, QString::fromStdString(message)),
        Q_ARG(int, Qt::AlignBottom|Qt::AlignHCenter),
        Q_ARG(QColor, QColor(55,55,55)));
    assert(invoked);
}

static void ShowProgress(SplashScreen *splash, const std::string &title, int nProgress, bool resume_possible)
{
    InitMessage(splash, title + std::string("\n") +
            (resume_possible ? SplashScreen::tr("(press q to shutdown and continue later)").toStdString()
                                : SplashScreen::tr("press q to shutdown").toStdString()) +
            strprintf("\n%d", nProgress) + "%");
}

void SplashScreen::subscribeToCoreSignals()
{
    // Connect signals to client
    m_handler_init_message = m_node->handleInitMessage(std::bind(InitMessage, this, std::placeholders::_1));
    m_handler_show_progress = m_node->handleShowProgress(std::bind(ShowProgress, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
    m_handler_init_wallet = m_node->handleInitWallet([this]() { handleLoadWallet(); });
}

void SplashScreen::handleLoadWallet()
{
    if (!WalletModel::isWalletEnabled()) return;
    m_handler_load_wallet = m_node->walletLoader().handleLoadWallet([this](std::unique_ptr<interfaces::Wallet> wallet) {
        m_connected_wallet_handlers.emplace_back(wallet->handleShowProgress(std::bind(ShowProgress, this, std::placeholders::_1, std::placeholders::_2, false)));
        m_connected_wallets.emplace_back(std::move(wallet));
    });
}

void SplashScreen::unsubscribeFromCoreSignals()
{
    // Disconnect signals from client
    m_handler_init_message->disconnect();
    m_handler_show_progress->disconnect();
    for (const auto& handler : m_connected_wallet_handlers) {
        handler->disconnect();
    }
    m_connected_wallet_handlers.clear();
    m_connected_wallets.clear();
}

void SplashScreen::showMessage(const QString &message, int alignment, const QColor &color)
{
    curMessage = message;
    curAlignment = alignment;
    curColor = color;
    update();
}

void SplashScreen::paintEvent(QPaintEvent *event)
{
    QPainter painter(this);
    painter.drawPixmap(0, 0, pixmap);
    QRect r = rect().adjusted(5, 5, -5, -5);
    painter.setPen(curColor);
    painter.drawText(r, curAlignment, curMessage);
}

void SplashScreen::closeEvent(QCloseEvent *event)
{
    shutdown(); // allows an "emergency" shutdown during startup
    event->ignore();
}
