// Pixelview modification: one native canvas, mutually exclusive send/receive controls.
#include <QToolButton>
#include <QCheckBox>
#include <QComboBox>
#include <QSpinBox>
#include <QInputDialog>
#include <QTabBar>
#include <QPointer>
#include <QLineEdit>
#include <QSysInfo>
#include <QUuid>
#include <utility/PixelviewKeychainTask.hpp>
#include <utility/PixelviewBackend.hpp>
#include <obs-module.h>

// In-memory exact-source binding; no source UUID or receive authority is saved.
static void PixelviewBindDeckLinkReceive(obs_source_t *source, bool receiving)
{
 calldata_t cd; calldata_init(&cd);
 calldata_set_ptr(&cd,"source",source); calldata_set_bool(&cd,"receiving",receiving);
 proc_handler_call(obs_get_proc_handler(),"pixelview_decklink_receive",&cd);
 calldata_free(&cd);
}

bool OBSBasic::PixelviewReceiveVideoBusy() const
{
 if (PixelviewSettingsBusy()) return true;
 // DeckLink can consume the main texture without obs_video_active().
 bool active = false;
 obs_enum_outputs([](void *opaque, obs_output_t *output) {
  if (obs_output_active(output)) *static_cast<bool *>(opaque) = true;
  return !*static_cast<bool *>(opaque);
 }, &active);
 return active;
}

bool OBSBasic::SetPixelviewReceivePrecision(bool enabled)
{
 if (PixelviewReceiveVideoBusy() || pixelviewReceivePrecisionFault) return false;
 if (enabled == pixelviewReceivePrecision) return true;
 obs_video_info current = {};
 if (!obs_get_video_info(&current)) return false;
 // Copy the module name: obs_reset_video tears down the previous video state.
 const std::string currentModule = current.graphics_module ? current.graphics_module : "";
 current.graphics_module = currentModule.c_str();
 obs_video_info target = enabled ? current : pixelviewSendVideo;
 if (enabled) {
  target.output_format = VIDEO_FORMAT_P010;
  target.colorspace = pixelviewReceiveHdr == 1 ? VIDEO_CS_2100_PQ : pixelviewReceiveHdr == 2 ? VIDEO_CS_2100_HLG : VIDEO_CS_709;
  target.range = VIDEO_RANGE_PARTIAL;
  // The receive canvas runs at the DeckLink output rate; the sender FPS stays in pixelviewSendVideo.
  if (pixelviewReceiveFPSNum && pixelviewReceiveFPSDen) {
   target.fps_num = pixelviewReceiveFPSNum;
   target.fps_den = pixelviewReceiveFPSDen;
  }
 } else {
  target.graphics_module = pixelviewSendRenderModule.c_str();
 }
 if (obs_reset_video(&target) != OBS_VIDEO_SUCCESS) {
  // Do not switch sources or mutate persisted sender settings on failure.
  if (obs_reset_video(&current) != OBS_VIDEO_SUCCESS) pixelviewReceivePrecisionFault = true;
  return false;
 }
 if (enabled) {
  pixelviewSendVideo = current;
  pixelviewSendRenderModule = currentModule;
  pixelviewSendVideo.graphics_module = pixelviewSendRenderModule.c_str();
  pixelviewSendSdrWhite = obs_get_video_sdr_white_level();
  pixelviewSendHdrPeak = obs_get_video_hdr_nominal_peak_level();
  obs_set_video_levels(pixelviewSendSdrWhite, pixelviewReceiveHdr ? (float)pixelviewReceiveHdrNits : pixelviewSendHdrPeak);
 } else {
  obs_set_video_levels(pixelviewSendSdrWhite, pixelviewSendHdrPeak);
 }
 pixelviewReceivePrecision = enabled;
 return true;
}

bool OBSBasic::PixelviewModeBusy() const
{
	return isClosing() || pixelviewShutdownPending || pixelviewReceiveCredentialBusy || pixelviewReceivePrecisionFault || pixelviewReceiveIntent || PixelviewSettingsBusy() ||
	       pixelviewLease.intent || pixelviewLease.pending || pixelviewLease.started || pixelviewStopPending ||
	       pixelviewUnpairPending || (pixelviewDesktop && pixelviewDesktop->exchanging);
}

OBSSource OBSBasic::PixelviewManagedSource()
{
	if (pixelviewReceiving) return pixelviewReceiveSource;
	// A visible test pattern stands in for the DeckLink input.
	const bool testPattern = PixelviewTestPatternActive();
	OBSSourceAutoRelease source = obs_get_source_by_name(testPattern ? pixelview::TestPatternSourceName : "Pixelview Capture");
	if (source && (obs_source_removed(source) ||
		       strcmp(obs_source_get_id(source), testPattern ? pixelview::TestPatternSourceId : "decklink-input") != 0)) return nullptr;
	return OBSSource(source.Get());
}

void OBSBasic::SetPixelviewReceiveStatus(const QString &text, ReceiveStatusTone tone)
{
	const char *color = tone == ReceiveStatusTone::Receiving ? "#55b879" :
		tone == ReceiveStatusTone::Connecting ? "#d8ad55" :
		tone == ReceiveStatusTone::Error ? "#ed8585" : "palette(window-text)";
	pixelviewReceiveStatus->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(QString::fromLatin1(color)));
	pixelviewReceiveStatus->setText(text);
	pixelviewReceiveStatusTone = tone;
}

void OBSBasic::InitPixelviewReceive(QWidget *sidebar)
{
	// Equal halves, including native styles with unequal text-size hints.
	class ModeTabs final : public QTabBar {
	public:
		using QTabBar::QTabBar;
		QSize tabSizeHint(int index) const override
		{
			QSize size = QTabBar::tabSizeHint(index);
			for (int tab = 0; tab < count(); ++tab)
				size = size.expandedTo(QTabBar::tabSizeHint(tab));
			return size;
		}
	};
	pixelviewModeTabs = new ModeTabs(sidebar);
	pixelviewModeTabs->setExpanding(true);
	pixelviewModeTabs->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
	pixelviewModeTabs->setObjectName(QStringLiteral("pixelviewModeTabs"));
	pixelviewModeTabs->addTab(QStringLiteral("Sending"));
	pixelviewModeTabs->addTab(QStringLiteral("Receiving"));
	// The brand is the first sidebar row; modes fill the next row, not the window.
	auto *sidebarLayout = qobject_cast<QVBoxLayout *>(sidebar->layout());
	sidebarLayout->insertWidget(1, pixelviewModeTabs);
	connect(pixelviewModeTabs, &QTabBar::currentChanged, this, &OBSBasic::SelectPixelviewMode);
	pixelviewReceivingPanel = new QWidget(sidebar);
	pixelviewReceivingPanel->setObjectName(QStringLiteral("pixelviewReceivingPanel"));
	sidebarLayout->addWidget(pixelviewReceivingPanel, 1);
	auto *rows = new QVBoxLayout(pixelviewReceivingPanel);
	rows->setContentsMargins(0, 0, 0, 0); rows->setSpacing(12);
	auto *connection = new QFrame(pixelviewReceivingPanel);
	connection->setObjectName(QStringLiteral("pixelviewReceiveConnection"));
	connection->setStyleSheet(QStringLiteral("QFrame#pixelviewReceiveConnection { background: palette(window); border: 1px solid palette(mid); border-radius: 6px; }"));
	auto *connectionRows = new QVBoxLayout(connection);
	connectionRows->setContentsMargins(12, 12, 12, 12); connectionRows->setSpacing(8);
	rows->addWidget(connection);
	auto *form = new QFormLayout;
	form->setRowWrapPolicy(QFormLayout::WrapAllRows);
	form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	pixelviewReceiveId = new QLineEdit(pixelviewReceivingPanel);
	pixelviewReceivePassword = new QLineEdit(pixelviewReceivingPanel);
	pixelviewReceiveName = new QLineEdit(pixelviewReceivingPanel);

	pixelviewReceivePassword->setEchoMode(QLineEdit::Password);
	pixelviewReceivePassword->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhNoPredictiveText);
	pixelviewReceiveId->setObjectName(QStringLiteral("pixelviewReceiveId"));
	pixelviewReceivePassword->setObjectName(QStringLiteral("pixelviewReceivePassword"));
	pixelviewReceiveName->setObjectName(QStringLiteral("pixelviewReceiveName"));
	auto *config = App()->GetUserConfig();
	config_set_default_int(config, "PixelviewReceive", "BufferMs", PixelviewReceiveDefaultBufferMs);
	pixelviewReceiveBufferMs = qBound(PixelviewReceiveDefaultBufferMs, (int)config_get_int(config, "PixelviewReceive", "BufferMs"), 2000);
	config_set_default_int(config, "PixelviewReceive", "ServerBufferMs", -1);
	pixelviewReceiveLastServerBufferMs = qBound(-1, (int)config_get_int(config, "PixelviewReceive", "ServerBufferMs"), 2000);
	// Last DeckLink output rate; unset follows the sender rate until an output mode is started.
	const uint64_t savedFPSNum = config_get_uint(config, "PixelviewReceive", "FPSNum");
	const uint64_t savedFPSDen = config_get_uint(config, "PixelviewReceive", "FPSDen");
	if (savedFPSNum && savedFPSDen && savedFPSNum <= 120000 && savedFPSDen <= 10000 && savedFPSNum / savedFPSDen <= 120) {
		pixelviewReceiveFPSNum = (uint32_t)savedFPSNum;
		pixelviewReceiveFPSDen = (uint32_t)savedFPSDen;
	}
	// Procs cannot be removed: register once and reach the live main window through a guarded pointer.
	static QPointer<OBSBasic> frameRateOwner;
	static bool frameRateProc = false;
	if (!frameRateOwner) frameRateOwner = this;
	if (!frameRateProc) {
		frameRateProc = true;
		proc_handler_add(obs_get_proc_handler(), "void pixelview_receive_frame_rate(int num, int den, out bool ok, out string error)",
			[](void *, calldata_t *cd) {
				QString error = QStringLiteral("Pixelview is closing.");
				const long long num = calldata_int(cd, "num"), den = calldata_int(cd, "den");
				const bool ok = frameRateOwner && num > 0 && den > 0 && num <= UINT32_MAX && den <= UINT32_MAX &&
					frameRateOwner->SetPixelviewReceiveFrameRate((uint32_t)num, (uint32_t)den, error);
				calldata_set_bool(cd, "ok", ok);
				calldata_set_string(cd, "error", ok ? "" : error.toUtf8().constData());
			}, nullptr);
	}
	pixelviewReceiveId->setText(QString::fromUtf8(config_get_string(config, "PixelviewReceive", "SessionId")));
	QString name = QString::fromUtf8(config_get_string(config, "PixelviewReceive", "Name"));
	pixelviewReceiveName->setText(name.isEmpty() ? QSysInfo::machineHostName() : name);
	auto *credentials = new QGridLayout;
	credentials->setHorizontalSpacing(12);
	credentials->setVerticalSpacing(4);
	credentials->setColumnStretch(0, 1);
	credentials->setColumnStretch(1, 1);
	credentials->addWidget(new QLabel(QStringLiteral("Session ID"), pixelviewReceivingPanel), 0, 0);
	auto *passwordHeader = new QWidget(pixelviewReceivingPanel);
	auto *passwordHeaderRow = new QHBoxLayout(passwordHeader);
	passwordHeaderRow->setContentsMargins(0, 0, 0, 0); passwordHeaderRow->setSpacing(6);
	passwordHeaderRow->addWidget(new QLabel(QStringLiteral("Password"), passwordHeader), 1);
	auto *reveal = new QToolButton(passwordHeader);
	reveal->setObjectName(QStringLiteral("pixelviewReceiveReveal"));
	reveal->setText(QStringLiteral("Show")); reveal->setCheckable(true); reveal->setAutoRaise(true);
	reveal->setToolTip(QStringLiteral("Show or hide the password while typing."));
	reveal->setStyleSheet(QStringLiteral("QToolButton { border: none; background: transparent; font-size: 11px; padding: 0; }"));
	connect(reveal, &QToolButton::toggled, this, [this, reveal](bool shown) {
		pixelviewReceivePassword->setEchoMode(shown ? QLineEdit::Normal : QLineEdit::Password);
		reveal->setText(shown ? QStringLiteral("Hide") : QStringLiteral("Show"));
	});
	passwordHeaderRow->addWidget(reveal, 0, Qt::AlignVCenter);
	credentials->addWidget(passwordHeader, 0, 1);
	credentials->addWidget(pixelviewReceiveId, 1, 0);
	credentials->addWidget(pixelviewReceivePassword, 1, 1);
	connectionRows->addLayout(credentials);
	form->addRow(QStringLiteral("Receiver name"), pixelviewReceiveName);
	connectionRows->addLayout(form);
	pixelviewReceiveStatus = new QLabel(pixelviewReceivingPanel);
	pixelviewReceiveStatus->setTextFormat(Qt::PlainText);
	pixelviewReceiveStatus->setWordWrap(true);
	pixelviewReceiveStatus->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	// Separate durable-storage diagnostics from authentication/media errors.
	pixelviewReceiveStorageStatus = new QLabel(pixelviewReceivingPanel);
	pixelviewReceiveStorageStatus->setObjectName(QStringLiteral("pixelviewReceiveStorageStatus"));
	pixelviewReceiveStorageStatus->setTextFormat(Qt::PlainText);
	pixelviewReceiveStorageStatus->setWordWrap(true);
	pixelviewReceiveStorageStatus->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	pixelviewReceiveStorageStatus->hide();
	connectionRows->addWidget(pixelviewReceiveStorageStatus);
	if (!pixelviewReceiveStore) pixelviewReceiveStore = pixelview::makeReceiveCredentialStore();
	pixelviewReceivePasswordOrigin = PixelviewReceiveOrigin();
	const auto credential = pixelviewReceiveStore->load(pixelviewReceivePasswordOrigin,
		pixelviewReceiveId->text().trimmed(), QString::fromUtf8(config_get_string(config, "PixelviewReceive", "CredentialRevision")));
	if (credential.state == pixelview::ReceiveCredentialStore::State::Found) pixelviewReceivePassword->setText(credential.password);
	else if (credential.state == pixelview::ReceiveCredentialStore::State::Error) {
		pixelviewReceiveCredentialUnavailable = true;
		pixelviewReceiveStorageStatus->setText(PIXELVIEW_PLATFORM_TEXT("The saved password could not be read. Click Start receiving so macOS can ask for access, or type it again.", "The saved password could not be read from Windows Credential Manager. Type it again."));
		pixelviewReceiveStorageStatus->show();
	}
	// Save edits without requiring Start. Deep links use a signal-blocked pair
	// replacement and one explicit save instead of triggering these handlers.
	connect(pixelviewReceiveId, &QLineEdit::textEdited, this, [this] {
		pixelviewReceiveCredentialUnavailable = false;
		pixelviewReceivePassword->clear();
		SavePixelviewReceive();
		RefreshPixelviewReceiveHint();
	});
	connect(pixelviewReceiveName, &QLineEdit::textEdited, this, [this] { SavePixelviewReceive(); RefreshPixelviewReceiveHint(); });
	connect(pixelviewReceivePassword, &QLineEdit::textEdited, this, [this] {
		pixelviewReceiveCredentialUnavailable = false;
		pixelviewReceivePasswordOrigin = PixelviewReceiveOrigin();
		pixelviewReceiveCredentialsDirty = true;
		RefreshPixelviewReceiveHint();
	});
	connect(pixelviewReceivePassword, &QLineEdit::editingFinished, this, [this] {
		if (!PixelviewModeBusy()) SavePixelviewReceive();
	});
	// The primary action follows the credentials; native output settings form
	// their own group below it (added after Start/status).
	auto *hardwareDivider = new QFrame(connection);
	hardwareDivider->setFrameShape(QFrame::HLine);
	auto *outputHint = new QLabel(QStringLiteral("Output"), pixelviewReceivingPanel);
	outputHint->setProperty("pixelviewHeading", true);
	outputHint->setStyleSheet(QStringLiteral("font-weight: 600;"));
	outputHint->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	// Find the module's translated action in the retained Tools menu; never reimplement SDI output.
	auto *decklink = new QPushButton(QStringLiteral("DeckLink output settings…"), pixelviewReceivingPanel);
	decklink->setObjectName(QStringLiteral("pixelviewDecklinkOutputSettings"));
	decklink->ensurePolished(); decklink->setFixedHeight(36);
	decklink->setToolTip(QStringLiteral("Device and output mode. While receiving, the output mode also sets the canvas frame rate, independent of the Sending frame rate."));
	connect(decklink, &QPushButton::clicked, this, [this] {
		if (isClosing() || pixelviewShutdownPending) return;
		auto *module = obs_get_module("decklink-output-ui");
		const char *label = module ? obs_module_get_locale_text(module, "Decklink Output") : nullptr;
		if (label) {
			for (auto *action : ui->menuTools->actions()) {
				if (action->text() == QString::fromUtf8(label)) { action->setEnabled(true); action->trigger(); return; }
			}
		}
		QMessageBox::information(this, QStringLiteral("DeckLink output"), QStringLiteral("Native DeckLink output settings are unavailable. Check the bundled module and Desktop Video installation."));
	});
	// HDR must match the sender: the stream cannot always say PQ versus HLG (VP9 cannot).
	config_set_default_int(config, "PixelviewReceive", "HDRNits", 1000);
	const QString savedTransfer = QString::fromUtf8(config_get_string(config, "PixelviewReceive", "HDRTransfer"));
	pixelviewReceiveHdrNits = qBound(100, (int)config_get_int(config, "PixelviewReceive", "HDRNits"), 10000);
	pixelviewReceiveHdr = !config_get_bool(config, "PixelviewReceive", "HDR") ? 0 : savedTransfer == QStringLiteral("hlg") ? 2 : 1;
	auto *hdrRow = new QHBoxLayout;
	hdrRow->setContentsMargins(0, 0, 0, 0); hdrRow->setSpacing(8);
	pixelviewReceiveHdrBox = new QCheckBox(QStringLiteral("HDR"), connection);
	pixelviewReceiveHdrBox->setObjectName(QStringLiteral("pixelviewReceiveHdr"));
	pixelviewReceiveHdrBox->setToolTip(QStringLiteral("Receive limited-range BT.2020 HDR. Must match the sender. The canvas and the DeckLink output switch to the chosen transfer."));
	pixelviewReceiveHdrBox->setChecked(pixelviewReceiveHdr != 0);
	pixelviewReceiveHdrTransfer = new QComboBox(connection);
	pixelviewReceiveHdrTransfer->setObjectName(QStringLiteral("pixelviewReceiveHdrTransfer"));
	pixelviewReceiveHdrTransfer->addItem(QStringLiteral("PQ"), QStringLiteral("pq"));
	pixelviewReceiveHdrTransfer->addItem(QStringLiteral("HLG"), QStringLiteral("hlg"));
	pixelviewReceiveHdrTransfer->setCurrentIndex(savedTransfer == QStringLiteral("hlg") ? 1 : 0);
	pixelviewReceiveHdrTransfer->setToolTip(QStringLiteral("The sender's HDR transfer function."));
	pixelviewReceiveHdrNitsBox = new QSpinBox(connection);
	pixelviewReceiveHdrNitsBox->setObjectName(QStringLiteral("pixelviewReceiveHdrNits"));
	pixelviewReceiveHdrNitsBox->setRange(100, 10000); pixelviewReceiveHdrNitsBox->setSingleStep(100);
	pixelviewReceiveHdrNitsBox->setSuffix(QStringLiteral(" nits"));
	pixelviewReceiveHdrNitsBox->setValue(pixelviewReceiveHdrNits);
	pixelviewReceiveHdrNitsBox->setToolTip(QStringLiteral("HDR nominal peak: the HLG system peak and the DeckLink mastering/content light level metadata."));
	// HDR shares the Output heading row: it sets what leaves the card, and an extra
	// row would not fit the minimum window height.
	hdrRow->addWidget(outputHint, 1);
	hdrRow->addWidget(pixelviewReceiveHdrBox);
	hdrRow->addWidget(pixelviewReceiveHdrTransfer);
	hdrRow->addWidget(pixelviewReceiveHdrNitsBox);
	auto applyHdr = [this] {
		const int hdr = !pixelviewReceiveHdrBox->isChecked() ? 0 : pixelviewReceiveHdrTransfer->currentIndex() == 1 ? 2 : 1;
		QString error;
		if (!SetPixelviewReceiveHdr(hdr, pixelviewReceiveHdrNitsBox->value(), error)) {
			const QSignalBlocker blockBox(pixelviewReceiveHdrBox), blockTransfer(pixelviewReceiveHdrTransfer), blockNits(pixelviewReceiveHdrNitsBox);
			pixelviewReceiveHdrBox->setChecked(pixelviewReceiveHdr != 0);
			if (pixelviewReceiveHdr) pixelviewReceiveHdrTransfer->setCurrentIndex(pixelviewReceiveHdr == 2 ? 1 : 0);
			pixelviewReceiveHdrNitsBox->setValue(pixelviewReceiveHdrNits);
			SetPixelviewReceiveStatus(error, ReceiveStatusTone::Error);
		}
		RefreshPixelviewModes();
	};
	connect(pixelviewReceiveHdrBox, &QCheckBox::toggled, this, applyHdr);
	connect(pixelviewReceiveHdrTransfer, &QComboBox::currentIndexChanged, this, applyHdr);
	connect(pixelviewReceiveHdrNitsBox, &QSpinBox::valueChanged, this, applyHdr);
	pixelviewReceiveButton = new QPushButton(QStringLiteral("Start receiving"), connection);
	pixelviewReceiveButton->setObjectName(QStringLiteral("pixelviewReceiveButton"));
	pixelviewReceiveButton->ensurePolished(); pixelviewReceiveButton->setFixedHeight(36);
	connectionRows->addWidget(pixelviewReceiveButton);
	connect(pixelviewReceiveButton, &QPushButton::clicked, this, [this] {
		// Only an operator Start renews the reconnect budget; the retry timer
		// also calls StartPixelviewReceive and must not.
		if (pixelviewReceiveIntent) StopPixelviewReceive(true); else { pixelviewReceiveRetries = 0; StartPixelviewReceive(); }
	});
	auto *statusRow = new QHBoxLayout;
	statusRow->setContentsMargins(0, 0, 0, 0); statusRow->setSpacing(8);
	statusRow->addWidget(pixelviewReceiveStatus, 1);
	pixelviewReceiveBuffer = new QToolButton(connection);
	pixelviewReceiveBuffer->setObjectName(QStringLiteral("pixelviewReceiveBuffer"));
	pixelviewReceiveBuffer->setAutoRaise(true);
	pixelviewReceiveBuffer->setStyleSheet(QStringLiteral("QToolButton { border: none; background: transparent; color: white; font-size: 11px; padding: 0; text-decoration: underline; }"
		"QToolButton:disabled { color: #8b8b93; text-decoration: none; }"));
	connect(pixelviewReceiveBuffer, &QToolButton::clicked, this, [this] {
		// On a server that shares its playback buffer this is that setting (the
		// last value seen while not receiving): the backend stores it and tells
		// admin and the engine.
		const bool shared = PixelviewReceiveServerBufferMs() >= 0;
		// Opens at what this Desktop uses (never below its 100 ms minimum), so a
		// server that is off or lower reads 100, and OK without a change sends nothing.
		const int current = PixelviewReceiveBufferMs();
		bool accepted = false;
		const int value = QInputDialog::getInt(this, QStringLiteral("Receive buffer"),
			shared ? QStringLiteral("This is the server's playback buffer, shared with Pixelview admin. "
						"Changing it applies to every viewer of this server.\n\n"
						"Pixelview Desktop never buffers less than %1 ms. A change is sent when receiving starts.\n\nPlayback buffer (milliseconds):").arg(PixelviewReceiveDefaultBufferMs) :
				 QStringLiteral("Keep this at 100 ms normally. If you see glitches, try increasing it.\n\n"
						"On a server that shares its playback buffer, a changed value becomes the server's buffer when receiving starts.\n\nJitter buffer (milliseconds):"),
			current, PixelviewReceiveDefaultBufferMs, pixelview::PixelviewReceiver::MaxPlayoutDelay, 10, &accepted);
		if (!accepted || value == current) return;
		if (shared && pixelviewReceiver && pixelviewReceiver->playoutDelay() >= 0) {
			// Applied when the backend confirms with the stored value (onPlayoutDelay).
			if (pixelviewReceiver->setPlayoutDelay(value))
				blog(LOG_INFO, "[pixelview-receive] asked the server to set its playback buffer to %d ms", value);
			else
				QMessageBox::warning(this, QStringLiteral("Receive buffer"), QStringLiteral("Not connected to the server. The playback buffer was not changed."));
			return;
		}
		pixelviewReceiveBufferMs = value;
		pixelviewReceivePendingBufferMs = value;
		RefreshPixelviewReceiveBuffer();
		auto *config = App()->GetUserConfig();
		config_set_int(config, "PixelviewReceive", "BufferMs", value);
		config_save_safe(config, "tmp", nullptr);
	});
	statusRow->addWidget(pixelviewReceiveBuffer, 0, Qt::AlignTop);
	RefreshPixelviewReceiveBuffer();
	connectionRows->addLayout(statusRow);
	connectionRows->addWidget(hardwareDivider);
	connectionRows->addLayout(hdrRow);
	connectionRows->addWidget(decklink);
	rows->addStretch(1);
	pixelviewReceiver = std::make_unique<pixelview::PixelviewReceiver>();
	pixelviewReceiver->onStopped = [this] { DisconnectPixelviewReceiveMedia(); };
	pixelviewReceiver->onPlayoutDelay = [this](int ms) {
		blog(LOG_INFO, "[pixelview-receive] server playback buffer %d ms", ms);
		// Remembered so the link keeps showing the server's value after Stop.
		if (ms != pixelviewReceiveLastServerBufferMs) {
			pixelviewReceiveLastServerBufferMs = ms;
			auto *config = App()->GetUserConfig();
			config_set_int(config, "PixelviewReceive", "ServerBufferMs", ms);
			config_save_safe(config, "tmp", nullptr);
		}
		if (isClosing() || pixelviewShutdownPending) return;
		RefreshPixelviewReceiveBuffer(); RefreshPixelviewModes();
		// A running receive retunes its jitter buffer in place; otherwise it
		// applies when the media connects.
		if (!pixelviewReceiveSource) return;
		calldata_t data; calldata_init(&data);
		calldata_set_int(&data, "latency", PixelviewReceiveBufferMs());
		proc_handler_call(obs_source_get_proc_handler(pixelviewReceiveSource), "set_latency", &data);
		calldata_free(&data);
	};
	pixelviewReceiver->onKicked = [this](const QString &session) {
		// Remember the kick locally so Start receiving refuses this session again.
		// A plain user-config entry, deliberately only a deterrent: the server
		// accepts a fresh login, and an operator can clear it by editing user.ini.
		auto *config = App()->GetUserConfig();
		QStringList blocked = QString::fromUtf8(config_get_string(config, "PixelviewReceive", "BlockedSessions")).split(',', Qt::SkipEmptyParts);
		if (!session.isEmpty() && !blocked.contains(session)) blocked.append(session);
		config_set_string(config, "PixelviewReceive", "BlockedSessions", blocked.join(',').toUtf8().constData());
		config_save_safe(config, "tmp", nullptr);
		if (isClosing() || pixelviewShutdownPending) return;
		SetPixelviewReceiveStatus(QStringLiteral("Removed from session %1 by its host. This receiver cannot rejoin it.").arg(session), ReceiveStatusTone::Error);
	};
	pixelviewReceiver->onChanged = [this] {
		// Receive lines carry the session and viewer they belong to, and the
		// state machine itself is logged so uploads show what happened.
		static const char *const states[] = {"idle", "authenticating", "registering", "ready", "reconnecting", "error"};
		// Only once the backend accepted the login: until then the session
		// field is whatever was typed, possibly a password in the wrong box.
		const bool signedIn = !pixelviewReceiver->clientToken().isEmpty();
		pixelview::LogCapture::instance().setReceiveContext(signedIn ? pixelviewReceiver->session() : QString(),
								    signedIn ? pixelviewReceiver->viewer() : QString());
		if (signedIn) pixelviewLogViewerToken = pixelviewReceiver->clientToken();
		blog(LOG_INFO, "[pixelview-receive] receiver %s: %s", states[(int)pixelviewReceiver->state()],
		     pixelviewReceiver->status().toUtf8().constData());
		if (isClosing() || pixelviewShutdownPending) return;
		// A buffer chosen before receiving started becomes the server's once a
		// sharing server has signed us in, as if it had been set while receiving.
		if (pixelviewReceiver->state() == pixelview::PixelviewReceiver::State::Ready && pixelviewReceivePendingBufferMs >= 0) {
			const int pending = pixelviewReceivePendingBufferMs;
			pixelviewReceivePendingBufferMs = -1;
			if (pixelviewReceiver->playoutDelay() >= 0 && pending != PixelviewReceiveBufferMs() && pixelviewReceiver->setPlayoutDelay(pending))
				blog(LOG_INFO, "[pixelview-receive] asked the server to set its playback buffer to %d ms (chosen before receiving)", pending);
		}
		RefreshPixelviewReceiveBuffer();
		// The stopped session's late Idle must not cancel a pending reconnect.
		if (pixelviewReceiveRetryTimer && pixelviewReceiveRetryTimer->isActive()) return;
		using State = pixelview::PixelviewReceiver::State;
		if (pixelviewReceiver->state() == State::Idle || pixelviewReceiver->state() == State::Error) pixelviewReceiveIntent = false;
		pixelviewReceiveFrames = 0;
		SetPixelviewReceiveStatus(pixelviewReceiver->status(), pixelviewReceiver->state() == State::Error ? ReceiveStatusTone::Error :
			pixelviewReceiver->state() == State::Idle ? ReceiveStatusTone::Idle : ReceiveStatusTone::Connecting);
		// A receive that ended on its own (expired authorization, error) clears the tray too.
		RefreshPixelviewModes(); RefreshPixelviewAudio(); RefreshPixelviewReceiveTray();
	};
	pixelviewReceiver->onEndpoint = [this](const QString &endpoint) {
		if (!pixelviewReceiveIntent || !pixelviewReceiving || isClosing() || pixelviewShutdownPending) return;
		if (!pixelviewReceiveSource) {
			pixelviewReceiveSource = OBSSourceAutoRelease(obs_source_create_private("pixelview_whep_source", "Pixelview Receive", nullptr));
			if (pixelviewReceiveSource) {
				auto *item = obs_scene_add(pixelviewReceiveScene, pixelviewReceiveSource);
				obs_transform_info info = {}; info.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
				info.bounds_type = OBS_BOUNDS_SCALE_INNER; info.bounds_alignment = OBS_ALIGN_CENTER;
				vec2_set(&info.scale, 1.f, 1.f); vec2_set(&info.bounds, 1920.f, 1080.f);
				if (item) { obs_sceneitem_set_info2(item, &info); obs_sceneitem_set_locked(item, true); }
			}
		}
		if (!pixelviewReceiveSource) { StopPixelviewReceive(true); SetPixelviewReceiveStatus(QStringLiteral("Native WHEP receive module unavailable."), ReceiveStatusTone::Error); return; }
		calldata_t data; calldata_init(&data);
		PixelviewBindDeckLinkReceive(pixelviewReceiveSource, true);
		calldata_set_string(&data, "endpoint", endpoint.toUtf8().constData());
		calldata_set_int(&data, "latency", PixelviewReceiveBufferMs());
		calldata_set_string(&data, "color", pixelviewReceiveHdr == 1 ? "pq" : pixelviewReceiveHdr == 2 ? "hlg" : "sdr");
		const bool accepted = proc_handler_call(obs_source_get_proc_handler(pixelviewReceiveSource), "connect", &data);
		calldata_free(&data);
		if (!accepted) { StopPixelviewReceive(true); SetPixelviewReceiveStatus(QStringLiteral("Native receive connection unavailable."), ReceiveStatusTone::Error); return; }
		SetPixelviewReceiveStatus(QStringLiteral("Authorized · connecting media…"), ReceiveStatusTone::Connecting); RefreshPixelviewAudio();
	};
	pixelviewReceiveRetryTimer = new QTimer(this);
	pixelviewReceiveRetryTimer->setSingleShot(true);
	connect(pixelviewReceiveRetryTimer, &QTimer::timeout, this, [this] {
		if (!pixelviewReceiveIntent || !pixelviewReceiving || isClosing() || pixelviewShutdownPending) return;
		pixelviewReceiveIntent = false; // StartPixelviewReceive refuses while busy
		StartPixelviewReceive();
		if (!pixelviewReceiveIntent) { RefreshPixelviewModes(); RefreshPixelviewReceiveTray(); }
	});
	pixelviewReceiveTimer = new QTimer(this);
	pixelviewReceiveTimer->setInterval(500);
	connect(pixelviewReceiveTimer, &QTimer::timeout, this, [this] {
		if (!pixelviewReceiveIntent || !pixelviewReceiveSource || isClosing() || pixelviewShutdownPending) return;
		calldata_t data; calldata_init(&data);
		if (proc_handler_call(obs_source_get_proc_handler(pixelviewReceiveSource), "get_status", &data)) {
			// Only fixed local labels: never render plugin errors or credential-bearing URLs.
			const char *state = calldata_string(&data, "state");
			const int64_t frames = calldata_int(&data, "frames");
			const bool fresh = frames > pixelviewReceiveFrames;
			pixelviewReceiveFrames = frames;
			if (state && (strcmp(state, "error") == 0 || strcmp(state, "ended") == 0)) {
				// Bounded plugin reasons only; the profile string itself is never rendered.
				const char *failure = calldata_string(&data, "failure");
				const bool hevc422 = failure && strcmp(failure, "unsupported-hevc-main-422-10") == 0;
				const bool hevcOther = failure && strcmp(failure, "unsupported-hevc-profile") == 0;
				const auto is = [failure](const char *reason) { return failure && strcmp(failure, reason) == 0; };
				const bool hevc444 = failure && strcmp(failure, "unsupported-hevc-main-444-10") == 0;
				const bool typed = (failure && *failure) || hevc422 || hevc444 || hevcOther;
				if (!typed) {
					// A stalled or ended stream reconnects on its own; typed
					// refusals need an operator change and never retry.
					RetryPixelviewReceive();
					calldata_free(&data);
					return;
				}
				StopPixelviewReceive(true);
				// HDR cannot change while the DeckLink output runs: say so up front.
				const QString first = PixelviewReceiveVideoBusy()
					? QStringLiteral("Open DeckLink output settings…, stop the output, then ") : QString();
				const auto colour = [&first](const char *rest) {
					QString text = QString::fromUtf8(rest);
					if (!first.isEmpty()) text[0] = text[0].toLower();
					return first + text;
				};
				SetPixelviewReceiveStatus(
					is("hdr-source-needs-hdr-receive") ?
					QStringLiteral("The sender is streaming HDR. ") + colour("Tick HDR, choose the sender's PQ or HLG, and start receiving again.") :
					is("sdr-source-in-hdr-receive") ?
					QStringLiteral("The sender is streaming SDR (BT.709). ") + colour("Untick HDR and start receiving again.") :
					is("hdr-transfer-mismatch") ?
					QStringLiteral("The sender uses the other HDR transfer. ") + colour("Switch between PQ and HLG and start receiving again.") :
					is("unsupported-colorimetry") ?
					QStringLiteral("The sender's colour format is not supported. Use limited-range BT.709 SDR or limited-range BT.2020 PQ/HLG on the sender.") :
					hevc422 ?
					PIXELVIEW_PLATFORM_TEXT("The sender is streaming HEVC 4:2:2 10-bit, which this Mac cannot decode. Please use the HEVC Main or Main10 profile on the sender.", "The sender is streaming HEVC 4:2:2 10-bit, which this computer cannot decode. Please use the HEVC Main or Main10 profile on the sender.") :
					hevc444 ?
					PIXELVIEW_PLATFORM_TEXT("The sender is streaming HEVC 4:4:4 10-bit, which this Mac cannot decode. Please use the HEVC Main or Main10 profile on the sender.", "The sender is streaming HEVC 4:4:4 10-bit, which this computer cannot decode. Please use the HEVC Main or Main10 profile on the sender.") :
					hevcOther ?
					QStringLiteral("The sender is using an unsupported HEVC profile. Please use the HEVC Main or Main10 profile on the sender.") :
					is("receive-runtime-unavailable") ?
					PIXELVIEW_PLATFORM_TEXT("Receiving could not start: its video components did not load on this Mac. Quit and reopen Pixelview Desktop, then start receiving again.", "Receiving could not start: its video components did not load on this computer. Quit and reopen Pixelview Desktop, then start receiving again.") :
					QStringLiteral("Receive media failed. Check connection and retry."), ReceiveStatusTone::Error);
			} else if (state && strcmp(state, "playing") == 0 && fresh) {
				pixelviewReceiveRetries = 0;
				SetPixelviewReceiveStatus(QStringLiteral("Receiving"), ReceiveStatusTone::Receiving);
			} else if (state && strcmp(state, "preparing") == 0) {
				// First receive of this launch: the plugin is loading its video components.
				SetPixelviewReceiveStatus(QStringLiteral("Preparing video components…"), ReceiveStatusTone::Connecting);
			} else {
				SetPixelviewReceiveStatus(QStringLiteral("Waiting for video…"), ReceiveStatusTone::Connecting);
			}
		} else {
			SetPixelviewReceiveStatus(QStringLiteral("Media status unavailable. Waiting for video…"), ReceiveStatusTone::Connecting);
		}
		calldata_free(&data);
	});
	// Reuse the native projector, including its Escape action; no second renderer.
	auto *view = menuBar()->addMenu(QStringLiteral("View"));
	auto *fullscreenMenu = view->addMenu(QStringLiteral("Fullscreen canvas"));
	connect(fullscreenMenu, &QMenu::aboutToShow, this, [this, fullscreenMenu] {
		fullscreenMenu->clear(); AddProjectorMenuMonitors(fullscreenMenu, this, &OBSBasic::OpenPreviewProjector);
	});
	// Fullscreen is shared canvas chrome, available only through native View.

	RefreshPixelviewReceiveHint();
	RefreshPixelviewModes();
}

// While signed in to a server that shares it, the receive buffer is the
// server's playback buffer, but never below the Desktop's 100 ms: off (0) and
// smaller values leave too little time for reordering and retransmission.
// Otherwise the local setting.
// While not receiving, the last server value seen stands in for it, and a value
// chosen in the dialog (sent once signed in) for both.
int OBSBasic::PixelviewReceiveServerBufferMs() const
{
	const int live = pixelviewReceiver ? pixelviewReceiver->playoutDelay() : -1;
	return live >= 0 ? live : pixelviewReceiveLastServerBufferMs;
}

int OBSBasic::PixelviewReceiveBufferMs() const
{
	const bool live = pixelviewReceiver && pixelviewReceiver->playoutDelay() >= 0;
	if (!live && pixelviewReceivePendingBufferMs >= 0) return pixelviewReceivePendingBufferMs;
	const int server = PixelviewReceiveServerBufferMs();
	return server >= 0 ? std::max(server, PixelviewReceiveDefaultBufferMs) : pixelviewReceiveBufferMs;
}

void OBSBasic::RefreshPixelviewReceiveBuffer()
{
	if (!pixelviewReceiveBuffer) return;
	const bool live = pixelviewReceiver && pixelviewReceiver->playoutDelay() >= 0;
	const int server = !live && pixelviewReceivePendingBufferMs >= 0 ? -1 : PixelviewReceiveServerBufferMs();
	// Say when the Desktop's floor applies instead of the server's value.
	pixelviewReceiveBuffer->setText(server == 0 ? QStringLiteral("Buffer: Off · %1 ms").arg(PixelviewReceiveDefaultBufferMs) :
		server > 0 && server < PixelviewReceiveDefaultBufferMs ?
		QStringLiteral("Buffer: %1 ms · server %2 ms").arg(PixelviewReceiveDefaultBufferMs).arg(server) :
		QStringLiteral("Buffer: %1 ms").arg(PixelviewReceiveBufferMs()));
	if (!pixelviewReceiveBuffer->isEnabled()) return; // RefreshPixelviewModes owns the receiving tooltip.
	pixelviewReceiveBuffer->setToolTip(server >= 0 ?
		QStringLiteral("The server's playback buffer, shared with Pixelview admin. Changing it here changes it for the whole server.") :
		QStringLiteral("WebRTC jitter buffer. While receiving, it follows the server's playback buffer from Pixelview admin."));
}

void OBSBasic::RefreshPixelviewReceiveHint()
{
	// Guidance only replaces idle guidance: errors stay visible until the next attempt.
	if (!pixelviewReceiveStatus || pixelviewReceiveIntent || pixelviewReceiveStatusTone != ReceiveStatusTone::Idle) return;
	const bool idMissing = pixelviewReceiveId->text().trimmed().isEmpty();
	const bool nameMissing = pixelviewReceiveName->text().trimmed().isEmpty();
	const bool passwordMissing = pixelviewReceivePassword->text().isEmpty() && !pixelviewReceiveCredentialUnavailable;
	SetPixelviewReceiveStatus(idMissing || nameMissing ? QStringLiteral("Enter the session ID and a receiver name, then click Start receiving.") :
		passwordMissing ? QStringLiteral("Enter the session password, then click Start receiving.") :
		QStringLiteral("Ready. Click Start receiving."), ReceiveStatusTone::Idle);
}

// The DeckLink output mode is the receive frame-rate setting: the output UI asks
// for the selected mode's exact rate before it starts, so canvas and card always
// match and the (pairing-locked) sender FPS is never involved or modified.
bool OBSBasic::SetPixelviewReceiveFrameRate(uint32_t num, uint32_t den, QString &error)
{
	if (!num || !den) { error = QStringLiteral("The DeckLink output mode reported no frame rate."); return false; }
	obs_video_info current = {};
	const bool live = pixelviewReceivePrecision && obs_get_video_info(&current);
	if (live && (!current.fps_num || !current.fps_den || uint64_t(current.fps_num) * den != uint64_t(num) * current.fps_den)) {
		if (isClosing() || pixelviewReceivePrecisionFault || PixelviewReceiveVideoBusy()) {
			error = QStringLiteral("The canvas frame rate cannot change while another output is active. Stop it and start the DeckLink output again.");
			return false;
		}
		// Copy the module name: obs_reset_video tears down the previous video state.
		const std::string currentModule = current.graphics_module ? current.graphics_module : "";
		current.graphics_module = currentModule.c_str();
		obs_video_info target = current;
		target.fps_num = num;
		target.fps_den = den;
		if (obs_reset_video(&target) != OBS_VIDEO_SUCCESS) {
			if (obs_reset_video(&current) != OBS_VIDEO_SUCCESS) pixelviewReceivePrecisionFault = true;
			error = QStringLiteral("Video could not be reset to the DeckLink output frame rate. Restart Pixelview if the preview stays black.");
			RefreshPixelviewModes();
			return false;
		}
		blog(LOG_INFO, "Pixelview receive canvas now follows the DeckLink output mode at %u/%u fps", num, den);
	}
	if (pixelviewReceiveFPSNum != num || pixelviewReceiveFPSDen != den) {
		// Remembered so the next switch to Receiving starts at the card's rate.
		pixelviewReceiveFPSNum = num;
		pixelviewReceiveFPSDen = den;
		auto *config = App()->GetUserConfig();
		config_set_uint(config, "PixelviewReceive", "FPSNum", num);
		config_set_uint(config, "PixelviewReceive", "FPSDen", den);
		config_save_safe(config, "tmp", nullptr);
	}
	return true;
}

// The receive colour mode is fixed per connection; the canvas follows it immediately
// in receive mode (which needs every output stopped), otherwise on the next switch.
bool OBSBasic::SetPixelviewReceiveHdr(int hdr, int nits, QString &error)
{
	if (hdr < 0 || hdr > 2 || nits < 100 || nits > 10000) { error = QStringLiteral("Invalid HDR setting."); return false; }
	if (pixelviewReceiveIntent) { error = QStringLiteral("Stop receiving to change HDR."); return false; }
	if (pixelviewReceivePrecision && hdr != pixelviewReceiveHdr) {
		obs_video_info current = {};
		if (isClosing() || pixelviewReceivePrecisionFault || PixelviewReceiveVideoBusy() || !obs_get_video_info(&current)) {
			error = QStringLiteral("Open DeckLink output settings…, stop the output, then change HDR and start it again.");
			return false;
		}
		// Copy the module name: obs_reset_video tears down the previous video state.
		const std::string currentModule = current.graphics_module ? current.graphics_module : "";
		current.graphics_module = currentModule.c_str();
		obs_video_info target = current;
		target.colorspace = hdr == 1 ? VIDEO_CS_2100_PQ : hdr == 2 ? VIDEO_CS_2100_HLG : VIDEO_CS_709;
		if (obs_reset_video(&target) != OBS_VIDEO_SUCCESS) {
			if (obs_reset_video(&current) != OBS_VIDEO_SUCCESS) pixelviewReceivePrecisionFault = true;
			error = QStringLiteral("Video could not be reset for HDR. Restart Pixelview if the preview stays black.");
			return false;
		}
	}
	if (hdr != pixelviewReceiveHdr || nits != pixelviewReceiveHdrNits)
		blog(LOG_INFO, "Pixelview receive colour: %s%s", hdr == 1 ? "HDR PQ" : hdr == 2 ? "HDR HLG" : "SDR BT.709",
		     hdr ? QStringLiteral(" at %1 nits").arg(nits).toUtf8().constData() : "");
	pixelviewReceiveHdr = hdr;
	pixelviewReceiveHdrNits = nits;
	if (pixelviewReceivePrecision) obs_set_video_levels(pixelviewSendSdrWhite, hdr ? (float)nits : pixelviewSendHdrPeak);
	auto *config = App()->GetUserConfig();
	config_set_bool(config, "PixelviewReceive", "HDR", hdr != 0);
	if (hdr) config_set_string(config, "PixelviewReceive", "HDRTransfer", hdr == 2 ? "hlg" : "pq");
	config_set_int(config, "PixelviewReceive", "HDRNits", nits);
	config_save_safe(config, "tmp", nullptr);
	return true;
}

void OBSBasic::SelectPixelviewMode(int index)
{
	if (index < 0 || index > 1 || PixelviewModeBusy()) { RefreshPixelviewModes(); return; }
	if (pixelviewReceiving == (index == 1)) return;
 // Allocate before reset so allocation failure cannot leave sender on a receive format.
 if (index == 1 && !pixelviewReceiveScene)
  pixelviewReceiveScene = OBSSceneAutoRelease(obs_scene_create_private("Pixelview Receive Canvas"));
 if (index == 1 && !pixelviewReceiveScene) { RefreshPixelviewModes(); return; }
 if (!SetPixelviewReceivePrecision(index == 1)) {
  SetPixelviewReceiveStatus(QStringLiteral("Could not change canvas precision. Stop active outputs and retry; restart the app if video reset failed."), ReceiveStatusTone::Error);
  RefreshPixelviewModes(); return;
 }
	if (properties) properties->close();
	ClearPixelviewAudio();
	OBSSourceAutoRelease capture = obs_get_source_by_name("Pixelview Capture");
	if (capture) obs_source_set_monitoring_enabled(capture, false);
	if (index == 1) {
		if (capture) {
			OBSDataAutoRelease settings = obs_source_get_settings(capture);
			obs_data_set_bool(settings, "deactivate_when_not_showing", true);
			obs_source_update(capture, settings);
		}
		if (!pixelviewReceiveScene) pixelviewReceiveScene = OBSSceneAutoRelease(obs_scene_create_private("Pixelview Receive Canvas"));
		if (!pixelviewReceiveScene) return;
		pixelviewSendOutput = OBSSourceAutoRelease(obs_get_output_source(0));
		// GetCurrentScene remains the sender: suppress its editing overlays and mouse edits.
		pixelviewSendPreviewLocked = ui->preview->Locked();
		ui->preview->SetLocked(true);
		obs_set_output_source(0, obs_scene_get_source(pixelviewReceiveScene));
	} else {
		DisconnectPixelviewReceiveMedia();
		obs_set_output_source(0, pixelviewSendOutput);
		pixelviewSendOutput = nullptr;
		ui->preview->SetLocked(pixelviewSendPreviewLocked);
	}
	pixelviewReceiving = index == 1;
	PixelviewBindDeckLinkReceive(pixelviewReceiveSource, pixelviewReceiving);
	// Remember the operator's mode so the next launch opens on the same tab.
	// Shutdown leaves receive mode through StopPixelviewReceive, never through here.
	config_set_string(App()->GetUserConfig(), "PixelviewReceive", "Mode", pixelviewReceiving ? "receiving" : "sending");
	config_save_safe(App()->GetUserConfig(), "tmp", nullptr);
	RefreshPixelviewDevices();
}

QString OBSBasic::PixelviewReceiveOrigin() const
{
	return pixelview::defaultBackendOrigin();
}

bool OBSBasic::SavePixelviewReceive()
{
	if (pixelviewReceiveCredentialBusy) return false;
	const QString origin = PixelviewReceiveOrigin();
	if (pixelviewReceivePasswordOrigin != origin) {
		pixelviewReceivePassword->clear();
		pixelviewReceiveCredentialUnavailable = false;
	}
	pixelviewReceivePasswordOrigin = origin;
	auto *config = App()->GetUserConfig();
	if (pixelviewReceiveCredentialUnavailable) {
		// Metadata-only save: neither rotate the revision nor touch the unknown
		// secret, even when safe-save fails. Start/focus-out are not password edits.
		config_set_string(config, "PixelviewReceive", "Name", pixelviewReceiveName->text().trimmed().toUtf8().constData());
		const bool saved = config_save_safe(config, "tmp", nullptr) == CONFIG_SUCCESS;
		pixelviewReceiveCredentialsDirty = !saved;
		pixelviewReceiveStorageStatus->setText(saved ?
			PIXELVIEW_PLATFORM_TEXT("The saved password could not be read. Click Start receiving so macOS can ask for access, or type it again.", "The saved password could not be read from Windows Credential Manager. Type it again.") :
			QStringLiteral("Changes could not be saved. Check the app's configuration folder permissions; the saved password is still unavailable."));
		pixelviewReceiveStorageStatus->show();
		return saved;
	}
	// Commit a new non-secret generation before replacing the Keychain record.
	// A failed write can therefore never reload the old password for this ID.
	const QString revision = QUuid::createUuid().toString(QUuid::WithoutBraces);
	config_set_string(config, "PixelviewReceive", "SessionId", pixelviewReceiveId->text().trimmed().toUtf8().constData());
	config_set_string(config, "PixelviewReceive", "Name", pixelviewReceiveName->text().trimmed().toUtf8().constData());
	config_set_string(config, "PixelviewReceive", "CredentialRevision", revision.toUtf8().constData());
	const bool configSaved = config_save_safe(config, "tmp", nullptr) == CONFIG_SUCCESS;
	const bool secretSaved = configSaved ? pixelviewReceiveStore->save(origin, pixelviewReceiveId->text().trimmed(), revision, pixelviewReceivePassword->text()) : pixelviewReceiveStore->clear();
	const bool saved = configSaved && secretSaved;
	pixelviewReceiveCredentialsDirty = !saved;
	pixelviewReceiveStorageStatus->setText(saved ? QString() : !configSaved ?
		QStringLiteral("Changes could not be saved. Check the app's configuration folder permissions; previous settings may return after reopening.") :
		PIXELVIEW_PLATFORM_TEXT("The password could not be saved to the Keychain. Click Start receiving so macOS can ask for access; it may need typing again after reopening.", "The password could not be saved to Windows Credential Manager; it may need typing again after reopening."));
	pixelviewReceiveStorageStatus->setVisible(!saved);
	return saved;
}

// The WHEP receive module is built only on macOS so far; check before authenticating.
static bool PixelviewReceiveAvailable()
{
	return obs_source_get_display_name("pixelview_whep_source") != nullptr;
}

void OBSBasic::StartPixelviewReceive()
{
	if (!pixelviewReceiving || !pixelviewReceiver || PixelviewModeBusy()) return;
	if (!PixelviewReceiveAvailable()) {
		pixelviewReceiveFrames = 0;
		SetPixelviewReceiveStatus(QStringLiteral("Receiving is not available in this version of Pixelview Desktop yet."), ReceiveStatusTone::Error);
		return;
	}
	const QString id = pixelviewReceiveId->text().trimmed(), name = pixelviewReceiveName->text().trimmed();
	if (id.isEmpty() || name.isEmpty()) { pixelviewReceiveFrames = 0; SetPixelviewReceiveStatus(QStringLiteral("Enter a session ID and receiver name."), ReceiveStatusTone::Error); return; }
	if (QString::fromUtf8(config_get_string(App()->GetUserConfig(), "PixelviewReceive", "BlockedSessions")).split(',', Qt::SkipEmptyParts).contains(id)) {
		pixelviewReceiveFrames = 0;
		SetPixelviewReceiveStatus(QStringLiteral("This receiver was removed from session %1 by its host and cannot rejoin it.").arg(id), ReceiveStatusTone::Error);
		return;
	}
	if (!pixelviewReceiver->setOrigin(QUrl(PixelviewReceiveOrigin()), pixelview::localDevelopmentEnabled())) { pixelviewReceiveFrames = 0; SetPixelviewReceiveStatus(QStringLiteral("Invalid backend origin."), ReceiveStatusTone::Error); return; }
	if (pixelviewReceivePasswordOrigin != PixelviewReceiveOrigin()) {
		SavePixelviewReceive(); // Apply the existing origin-bound password reset before snapshotting work.
		SetPixelviewReceiveStatus(QStringLiteral("Backend changed. Enter the receiver password again."), ReceiveStatusTone::Error);
		return;
	}
	auto start = [this, id, name] {
		pixelviewReceiveIntent = true;
		QString password = pixelviewReceivePassword->text();
		pixelviewReceiver->start(id, password, name); password.clear();
		pixelviewReceiveTimer->start(); RefreshPixelviewModes(); RefreshPixelviewReceiveTray();
	};
	// Authorization belongs to the ordinary Start action, never a separate
	// Keychain control or an automatic reconnect/focus-out/polling callback.
	if (pixelviewReceiveCredentialUnavailable || pixelviewReceiveCredentialsDirty) {
		const bool reading = pixelviewReceiveCredentialUnavailable;
		const QString origin = PixelviewReceiveOrigin(), session = id;
		const QString password = pixelviewReceivePassword->text();
		auto *config = App()->GetUserConfig();
		QString revision = QString::fromUtf8(config_get_string(config, "PixelviewReceive", "CredentialRevision"));
		if (!reading) {
			revision = QUuid::createUuid().toString(QUuid::WithoutBraces);
			config_set_string(config, "PixelviewReceive", "SessionId", session.toUtf8().constData());
			config_set_string(config, "PixelviewReceive", "Name", name.toUtf8().constData());
			config_set_string(config, "PixelviewReceive", "CredentialRevision", revision.toUtf8().constData());
			if (config_save_safe(config, "tmp", nullptr) != CONFIG_SUCCESS) {
				pixelviewReceiveStorageStatus->setText(QStringLiteral("Receiver changes could not be saved. The saved password was not changed."));
				pixelviewReceiveStorageStatus->show(); start(); return;
			}
		}
		pixelviewReceiveCredentialBusy = true; RefreshPixelviewModes();
		const auto store = pixelviewReceiveStore;
		pixelview::runKeychainUserAction(this, [store, reading, origin, session, revision, password] {
			using State = pixelview::ReceiveCredentialStore::State;
			if (reading) return store->load(origin, session, revision);
			return pixelview::ReceiveCredentialStore::Result{store->save(origin, session, revision, password) ? State::Found : State::Error, {}};
		}, [this, reading, origin, start](pixelview::ReceiveCredentialStore::Result result) {
			pixelviewReceiveCredentialBusy = false;
			if (isClosing() || pixelviewShutdownPending) return;
			RefreshPixelviewModes();
			if (result.state == pixelview::ReceiveCredentialStore::State::Error) {
				pixelviewReceiveStorageStatus->setText(QStringLiteral("Password access was canceled or failed. The saved password was not removed. Click Start receiving to retry, or re-enter the password."));
				pixelviewReceiveStorageStatus->show();
				if (!reading) start(); // Current explicit input is still usable.
				return;
			}
			if (reading) pixelviewReceivePassword->setText(result.password);
			pixelviewReceivePasswordOrigin = origin;
			pixelviewReceiveCredentialUnavailable = false; pixelviewReceiveCredentialsDirty = false;
			pixelviewReceiveStorageStatus->clear(); pixelviewReceiveStorageStatus->hide();
			start();
		});
		return;
	}
	SavePixelviewReceive(); // Storage failure is reported separately; current input remains usable.
	start();
}

// Tear the stalled session down and start a fresh one after a backoff
// (2, 4, 8, then every 10 s). The intent stays set while waiting, so the button
// reads Stop receiving (which cancels) and the mode stays locked. Only fresh
// video or an operator Start resets the count, so a sender that stopped
// streaming ends the receive after PixelviewReceiveMaxRetries attempts.
void OBSBasic::RetryPixelviewReceive()
{
	StopPixelviewReceive(true);
	if (!pixelviewReceiving || isClosing() || pixelviewShutdownPending || !pixelviewReceiveRetryTimer) return;
	if (pixelviewReceiveRetries >= PixelviewReceiveMaxRetries) {
		blog(LOG_WARNING, "[pixelview-receive] media stopped; giving up after %d reconnect attempts", pixelviewReceiveRetries);
		SetPixelviewReceiveStatus(QStringLiteral("The sender stopped streaming. Gave up after %1 reconnect attempts. Click Start receiving to try again.")
			.arg(pixelviewReceiveRetries), ReceiveStatusTone::Error);
		return; // StopPixelviewReceive already released the mode lock and tray.
	}
	const int seconds = pixelviewReceiveRetries < 3 ? 2 << pixelviewReceiveRetries : 10;
	++pixelviewReceiveRetries;
	blog(LOG_WARNING, "[pixelview-receive] media stopped; reconnecting in %d s (attempt %d of %d)", seconds,
	     pixelviewReceiveRetries, PixelviewReceiveMaxRetries);
	pixelviewReceiveIntent = true;
	SetPixelviewReceiveStatus(QStringLiteral("Stream interrupted. Reconnecting in %1 s (attempt %2 of %3)…")
		.arg(seconds).arg(pixelviewReceiveRetries).arg(PixelviewReceiveMaxRetries), ReceiveStatusTone::Connecting);
	pixelviewReceiveRetryTimer->start(seconds * 1000);
	RefreshPixelviewModes();
	RefreshPixelviewReceiveTray();
}

void OBSBasic::DisconnectPixelviewReceiveMedia()
{
	PixelviewBindDeckLinkReceive(nullptr, pixelviewReceiving);
	pixelviewReceiveFrames = 0;
	ClearPixelviewAudio();
	if (!pixelviewReceiveSource) return;
	obs_source_set_monitoring_enabled(pixelviewReceiveSource, false);
	calldata_t data; calldata_init(&data);
	proc_handler_call(obs_source_get_proc_handler(pixelviewReceiveSource), "disconnect", &data);
	calldata_free(&data);
	if (pixelviewReceiveScene) {
		if (auto *item = obs_scene_find_source(pixelviewReceiveScene, "Pixelview Receive")) obs_sceneitem_remove(item);
	}
	pixelviewReceiveSource = nullptr;
}

void OBSBasic::StopPixelviewReceive(bool keepReceiving)
{
	if (pixelviewReceiveRetryTimer) pixelviewReceiveRetryTimer->stop();
	pixelviewReceiveFrames = 0;
	if (pixelviewReceiveStatus) SetPixelviewReceiveStatus(keepReceiving && !isClosing() && !pixelviewShutdownPending ?
		QStringLiteral("Stopped. Click Start receiving to reconnect.") : QStringLiteral("Not receiving."), ReceiveStatusTone::Idle);
	pixelviewReceiveIntent = false;
	if (pixelviewReceiveTimer) pixelviewReceiveTimer->stop();
	// UI Stop retains the masked form; native close/shutdown drops its copy.
	if (!keepReceiving && pixelviewReceivePassword) {
		// Cmd-Q can precede editingFinished. Flush the latest operator edit once,
		// never replace the durable password with the shutdown-cleared form.
		if (pixelviewReceiveCredentialsDirty) SavePixelviewReceive();
		pixelviewReceiveCredentialsDirty = false;
		pixelviewReceivePassword->clear();
	}
	if (pixelviewReceiver) pixelviewReceiver->stop();
	DisconnectPixelviewReceiveMedia();
	// No-argument callers are native close/shutdown. UI Stop/errors retain the
	// receive canvas and its editing lock so hidden sender framing stays protected.
	if (!keepReceiving && pixelviewReceiving && SetPixelviewReceivePrecision(false)) {
		obs_set_output_source(0, pixelviewSendOutput);
		pixelviewSendOutput = nullptr;
		ui->preview->SetLocked(pixelviewSendPreviewLocked);
		pixelviewReceiving = false;
		PixelviewBindDeckLinkReceive(nullptr, false);
	}
	RefreshPixelviewModes();
	RefreshPixelviewAudio();
	RefreshPixelviewReceiveTray();
}

void OBSBasic::RefreshPixelviewModes()
{
	if (!pixelviewModeTabs) return;
	const bool busy = PixelviewModeBusy();
	const QSignalBlocker blocker(pixelviewModeTabs);
	pixelviewModeTabs->setCurrentIndex(pixelviewReceiving ? 1 : 0);
	pixelviewModeTabs->setEnabled(!busy);
	// Say why the tabs are locked instead of leaving them silently grey.
	const QString lock = !busy ? QString() : pixelviewReceiveIntent ? QStringLiteral("Stop receiving to switch modes.") :
		QStringLiteral("Wait for the current operation to finish before switching modes.");
	pixelviewModeTabs->setTabToolTip(0, lock);
	pixelviewModeTabs->setTabToolTip(1, lock);
	// Re-evaluated on every refresh: modules may load after the first call.
	const bool receiveAvailable = pixelviewReceiving || PixelviewReceiveAvailable();
	pixelviewModeTabs->setTabEnabled(1, receiveAvailable);
	if (!receiveAvailable)
		pixelviewModeTabs->setTabToolTip(1, QStringLiteral("Receiving is not available in this version of Pixelview Desktop yet."));
	pixelviewSendingPanel->setVisible(!pixelviewReceiving);
	pixelviewReceivingPanel->setVisible(pixelviewReceiving);
	pixelviewReceiveId->setEnabled(!busy);
	pixelviewReceivePassword->setEnabled(!busy);
	pixelviewReceiveName->setEnabled(!busy);
	// Read-only (greyed) while receiving: set it before Start receiving, or in
	// Pixelview admin, whose changes still apply live.
	pixelviewReceiveBuffer->setEnabled(!busy);
	if (busy) pixelviewReceiveBuffer->setToolTip(QStringLiteral("Stop receiving to change the buffer here, or change it in Pixelview admin."));
	else RefreshPixelviewReceiveBuffer();
	pixelviewReceiveHdrBox->setEnabled(!busy);
	pixelviewReceiveHdrTransfer->setEnabled(!busy && pixelviewReceiveHdrBox->isChecked());
	pixelviewReceiveHdrNitsBox->setEnabled(!busy && pixelviewReceiveHdrBox->isChecked());
	pixelviewReceiveButton->setText(pixelviewReceiveIntent ? QStringLiteral("Stop receiving") : QStringLiteral("Start receiving"));
	pixelviewReceiveButton->setEnabled(!isClosing() && !pixelviewShutdownPending && (pixelviewReceiveIntent || !busy));
}
