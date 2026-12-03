"""Compile production mode widget refresh with real Qt; source boundary checks."""
import os
import pathlib
import subprocess
import tempfile
import unittest
import uuid
from test_stream_lock import body
ROOT = pathlib.Path(__file__).resolve().parents[2]
INC = ROOT / 'frontend/widgets/OBSBasic_PixelviewReceive.inc'

class ReceiveUI(unittest.TestCase):
    def test_compact_native_receive_layout(self):
        self._run_native_receive_ui(layout_only=True)

    def test_full_native_receive_ui(self):
        self._run_native_receive_ui()

    def test_offline_native_receive_lifecycle(self):
        self._run_native_receive_ui(offline=True)

    def test_offline_frame_telemetry(self):
        self._run_native_receive_ui(offline=True, layout_only=True)

    def test_unavailable_credential_preserved_until_explicit_replacement(self):
        self._run_native_receive_ui(offline=True, credential_error=True)

    def _run_native_receive_ui(self, layout_only=False, offline=False, credential_error=False):
        header=(ROOT/'frontend/widgets/OBSBasic.hpp').read_text()
        declarations=header.split('void InitPixelviewReceive',1)[1].split('void ShowPixelviewLicense',1)[0]
        code=(ROOT/'test/pixelview/receive_ui_native.cpp.in').read_text().replace('// DECLARATIONS', 'void InitPixelviewReceive'+declarations)
        main=(ROOT/'frontend/widgets/OBSBasic.cpp').read_text()
        shell=body(main, 'InitPixelview')
        shell=shell[shell.index('auto *bar = new QToolBar'):shell.index('pixelviewFPS = new QComboBox')]
        transport=body(main, 'InitPixelviewStreaming')
        transport=transport[transport.index('auto *separator = new QFrame'):transport.index('// Keep OBSBasicStatusBar')]
        code=code.replace('// SIDEBAR SETUP', shell + '\nsidebarLayout->addStretch(1);\n' + transport + '\nInitPixelviewReceive(sharedSidebar);')
        qt=next((ROOT/'.deps').glob('obs-deps-qt*/lib/QtWidgets.framework')).parent
        deps=next((ROOT/'.deps').glob('obs-deps-20*/lib'))
        frameworks=ROOT/'build_macos/libobs/RelWithDebInfo'
        with tempfile.TemporaryDirectory() as td:
            src=pathlib.Path(td)/'native.cpp'; src.write_text(code); exe=pathlib.Path(td)/'native'
            subprocess.run(['clang++','-std=c++17','-fPIC','-I'+str(ROOT),'-I'+str(ROOT/'frontend'),'-I'+str(ROOT/'libobs'),'-I'+str(ROOT/'build_macos/config'),'-I'+str(ROOT/'build_macos/libobs'),'-I'+str(deps.parent/'include'),'-I'+str(qt/'QtWidgets.framework/Headers'),'-I'+str(qt/'QtCore.framework/Headers'),'-I'+str(qt/'QtGui.framework/Headers'),'-F'+str(qt),'-F'+str(frameworks),'-framework','QtWidgets','-framework','QtGui','-framework','QtCore','-framework','libobs','-Wl,-rpath,'+str(qt),'-Wl,-rpath,'+str(frameworks),'-Wl,-rpath,'+str(deps),str(src),str(ROOT/'frontend/utility/PixelviewReceiver.cpp'),str(ROOT/'frontend/utility/PixelviewReceiveCredentialStoreMac.mm'),'-fobjc-arc','-framework','Security','-framework','Foundation','-framework','LocalAuthentication','-o',str(exe)],check=True)
            service = 'com.pixelview.test.receiver.' + str(uuid.uuid4())
            if offline:
                run = subprocess.run([str(exe),td+'/offline.ini',service] + (['credential-error'] if credential_error else ['layout'] if layout_only else []),env={**os.environ,'QT_QPA_PLATFORM':'offscreen','PIXELVIEW_RECEIVE_OFFLINE':'1'},timeout=30,capture_output=True,text=True)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                return
            try:
                layout = subprocess.run([str(exe),td+'/layout.ini',service,'layout'],env={**os.environ,'QT_QPA_PLATFORM':'offscreen'},timeout=30,capture_output=True,text=True)
                self.assertEqual(layout.returncode, 0, layout.stdout + layout.stderr)
                if layout_only:
                    return
                run = subprocess.run([str(exe),td+'/receiver.ini',service],env={**os.environ,'QT_QPA_PLATFORM':'offscreen'},timeout=30,capture_output=True,text=True)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                restarts = []
                for mode in ('restore', 'other-pairing', 'other-origin', 'missing', 'denied', 'corrupt'):
                    if mode in ('denied', 'corrupt'):
                        # Only the corrupt-data fixture trusts the reader. The denied
                        # fixture deliberately belongs to security, exercising the
                        # legacy ACL path that must fail without an access dialog.
                        trusted = ['-T', str(exe)] if mode == 'corrupt' else []
                        # Recreate rather than updating the previous fixture's ACL.
                        deleted = subprocess.run(['security','delete-generic-password','-s',service,'-a','latest-session'],capture_output=True,timeout=10)
                        self.assertIn(deleted.returncode, (0, 44))
                        subprocess.run(['security','add-generic-password','-s',service,'-a','latest-session','-w','invalid-fixture',*trusted],check=True,capture_output=True,timeout=10)
                    restarted = subprocess.run([str(exe),td+'/receiver.ini',service,mode],env={**os.environ,'QT_QPA_PLATFORM':'offscreen'},timeout=30,capture_output=True,text=True)
                    self.assertEqual(restarted.returncode, 0, restarted.stdout + restarted.stderr)
                    restarts.append(restarted.stdout + restarted.stderr)
            finally:
                subprocess.run(['security','delete-generic-password','-s',service,'-a','latest-session'],capture_output=True,timeout=10)
                absent = subprocess.run(['security','find-generic-password','-s',service,'-a','latest-session'],capture_output=True,timeout=10)
                self.assertEqual(absent.returncode, 44, 'Isolated receive Keychain fixture must be absent after cleanup')
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            for secret in ('policy-password', 'never-persist-me', 'corrected-password', 'päss', 'cMOkc3M', 'edited-password', 'failed-password', 'restart-password'):
                self.assertNotIn(secret, run.stdout + run.stderr + ''.join(restarts))
                for saved in pathlib.Path(td).glob('receiver.ini*'):
                    self.assertNotIn(secret.encode(), saved.read_bytes())

    def test_native_receive_credentials_lifecycle_and_shared_outputs(self):
        self.assertTrue(INC.exists())
        text = INC.read_text()
        self.assertIn('void OBSBasic::InitPixelviewReceive', text)
        init = body(text, 'InitPixelviewReceive')
        self.assertIn('QLineEdit::Password', init)
        self.assertIn('QSysInfo::machineHostName()', init)
        self.assertIn('config_set_default_int(config, "PixelviewReceive", "BufferMs", PixelviewReceiveDefaultBufferMs)', init)
        self.assertIn('static constexpr int PixelviewReceiveDefaultBufferMs = 100;', (ROOT/'frontend/widgets/OBSBasic.hpp').read_text())
        self.assertIn('QInputDialog::getInt', init)
        self.assertIn('Keep this at 100 ms normally. If you see glitches, try increasing it.', init)
        self.assertIn('RefreshPixelviewReceiveBuffer();', init)
        buffer = body(text, 'RefreshPixelviewReceiveBuffer')
        self.assertIn('QStringLiteral("Buffer: %1 ms").arg(PixelviewReceiveBufferMs())', buffer)
        self.assertIn('QStringLiteral("Buffer: Off · %1 ms").arg(PixelviewReceiveDefaultBufferMs)', buffer)
        # While signed in to a sharing server the buffer is the server's playback buffer.
        self.assertIn('int OBSBasic::PixelviewReceiveBufferMs() const', text)
        # The server value never takes the Desktop below its 100 ms floor.
        self.assertIn('server >= 0 ? std::max(server, PixelviewReceiveDefaultBufferMs) : pixelviewReceiveBufferMs', text)
        # After Stop the link keeps the last server value (persisted), not the local fallback.
        self.assertIn('return live >= 0 ? live : pixelviewReceiveLastServerBufferMs;', text)
        self.assertIn('config_set_int(config, "PixelviewReceive", "ServerBufferMs", ms);', init)
        self.assertIn('QStringLiteral("Buffer: %1 ms · server %2 ms").arg(PixelviewReceiveDefaultBufferMs).arg(server)', buffer)
        self.assertIn('Pixelview Desktop never buffers less than %1 ms', init)
        # The dialog opens at the value in use and cannot go below the minimum.
        self.assertIn('current, PixelviewReceiveDefaultBufferMs, pixelview::PixelviewReceiver::MaxPlayoutDelay, 10, &accepted)', init)
        self.assertIn('if (!accepted || value == current) return;', init)
        self.assertNotIn('0 turns it off', init)
        # A value chosen before signing in is sent to a sharing server at Ready.
        self.assertIn('pixelviewReceivePendingBufferMs = value;', init)
        self.assertIn('pixelviewReceiver->setPlayoutDelay(pending)', init)
        # Greyed out (read-only) while receiving.
        self.assertIn('pixelviewReceiveBuffer->setEnabled(!busy);', text)
        self.assertIn('QToolButton:disabled { color: #8b8b93; text-decoration: none; }', init)
        self.assertIn('pixelviewReceiver->setPlayoutDelay(value)', init)
        self.assertIn('"set_latency"', init)
        self.assertNotIn('Buffer: %1 ms…', init)
        self.assertIn('color: white', init)
        self.assertIn('calldata_set_int(&data, "latency", PixelviewReceiveBufferMs())', init)
        self.assertNotIn('->start(', init)
        start = body(text, 'StartPixelviewReceive')
        self.assertLess(start.index('PixelviewModeBusy()'), start.index('->start('))
        self.assertNotIn('pixelviewReceivePassword->clear()', start)
        self.assertNotRegex(text, r'config_set_string\([^;]*(?:Password|Endpoint|endpoint|password)')
        self.assertIn('obs_source_create_private("pixelview_whep_source"', text)
        self.assertIn('obs_scene_create_private', text)
        self.assertIn('proc_handler_call', text)
        switch = body(text, 'SelectPixelviewMode')
        self.assertLess(switch.index('PixelviewModeBusy()'), switch.index('pixelviewReceiving ='))
        self.assertIn('deactivate_when_not_showing', switch)
        self.assertIn('obs_set_output_source', switch)
        self.assertIn('ClearPixelviewAudio()', switch)
        audio=(ROOT/'frontend/widgets/OBSBasic_PixelviewAudio.inc').read_text()
        self.assertIn('PixelviewManagedSource()', audio)
        self.assertIn('source == pixelviewReceiveSource', body(audio, 'SavePixelviewAudioSource'))
        main=(ROOT/'frontend/widgets/OBSBasic.cpp').read_text()
        # Receive teardown now starts in the close-event gate shared with closeWindow.
        self.assertIn('StopPixelviewReceive()', body(main, 'PixelviewShutdownReady'))
        self.assertIn('PixelviewShutdownReady()', body(main, 'closeWindow'))
        self.assertIn('StopPixelviewReceive()', body(main.replace(' noexcept', ''), 'applicationShutdown'))
        self.assertIn('AddProjectorMenuMonitors', init)
        self.assertIn('OpenPreviewProjector', init)
        self.assertIn('strcmp(state, "ended")', init)
        self.assertIn('obs_module_get_locale_text', init)
        self.assertNotIn('new OBSQTDisplay', text)

    def test_shared_monitor_device_receive_and_native_busy_guards(self):
        audio=(ROOT/'frontend/widgets/OBSBasic_PixelviewAudio.inc').read_text()
        refresh=body(audio, 'RefreshPixelviewAudio')
        enabled=refresh.split('pixelviewMonitorDevice->setEnabled(',1)[1].split(';',1)[0][:-1]
        handler=body(audio, 'SelectPixelviewMonitorDevice')
        guard=handler.split('if ((PixelviewConfigurationLocked()',1)[1].split(' {',1)[0]
        guard='(PixelviewConfigurationLocked()'+guard[:-1]
        configuration=body((ROOT/'frontend/widgets/OBSBasic_PixelviewDesktop.inc').read_text(), 'PixelviewConfigurationLocked')
        decklink=body(INC.read_text(), 'InitPixelviewReceive').split('connect(decklink,',1)[1].split('[this] {',1)[1].split('auto *module',1)[0]
        code=r'''#include <cassert>
int main() {
 bool pixelviewReceiving=false, pixelviewPairingDurable=false, nativeBusy=false;
 bool pixelviewShutdownPending=false, pixelviewAudioShuttingDown=false, closing=false, available=true;
 auto isClosing=[&]{return closing;};
 auto PixelviewSettingsBusy=[&]{return nativeBusy;};
 struct {bool intent=false;} pixelviewLease;
 auto PixelviewConfigurationLocked=[&]{ CONFIGURATION };
 auto obs_audio_monitoring_available=[&]{return available;};
 auto enabled=[&]{return ENABLED;};
 auto blocked=[&]{return GUARD;};
 assert(!enabled() && blocked());
 pixelviewReceiving=true; assert(enabled() && !blocked());
 nativeBusy=true; assert(!enabled() && blocked()); nativeBusy=false;
 for(bool *flag : {&pixelviewShutdownPending,&pixelviewAudioShuttingDown,&closing}) {
  *flag=true; assert(!enabled() && blocked()); *flag=false;
 }
 available=false; assert(!enabled() && blocked()); available=true;
 pixelviewReceiving=false; pixelviewPairingDurable=true; assert(enabled() && !blocked());
 int opened=0; auto openDecklink=[&]{ DECKLINK ++opened; };
 nativeBusy=true; openDecklink(); assert(opened==1); // Live playout settings remain usable.
 pixelviewShutdownPending=true; openDecklink(); assert(opened==1);
 pixelviewShutdownPending=false; closing=true; openDecklink(); assert(opened==1);
}
'''.replace('#include <cassert>', '#include <cassert>\n#include <initializer_list>').replace('ENABLED', enabled).replace('GUARD', guard).replace('DECKLINK', decklink).replace('CONFIGURATION', configuration)
        with tempfile.TemporaryDirectory() as td:
            src=pathlib.Path(td)/'guards.cpp'; src.write_text(code); exe=pathlib.Path(td)/'guards'
            subprocess.run(['clang++','-std=c++17',str(src),'-o',str(exe)],check=True)
            subprocess.run([str(exe)],check=True)

    def test_actual_mode_widgets_and_busy_lock(self):
        self.assertTrue(INC.exists(), 'Native receive UI is missing')
        text = INC.read_text()
        refresh = body(text, 'RefreshPixelviewModes')
        qt = next((ROOT / '.deps').glob('obs-deps-qt*/lib/QtWidgets.framework')).parent
        code = '''#include <QtWidgets/QtWidgets>
#include <cassert>
static bool receiveModule=true;
static bool PixelviewReceiveAvailable() { return receiveModule; }
namespace pixelview { struct PixelviewReceiver {
enum class State { Idle, Ready }; State current=State::Idle; int delay=-1;
State state() const { return current; } int playoutDelay() const { return delay; } }; }
class OBSBasic { public:
std::unique_ptr<pixelview::PixelviewReceiver> pixelviewReceiver=std::make_unique<pixelview::PixelviewReceiver>();
bool receive=false, busy=false, closing=false;
QTabBar tabs; QWidget sending, receiving; QLineEdit id, password, name; QPushButton start; QToolButton buffer;
QTabBar *pixelviewModeTabs=&tabs;
QWidget *pixelviewSendingPanel=&sending, *pixelviewReceivingPanel=&receiving;
QLineEdit *pixelviewReceiveId=&id, *pixelviewReceivePassword=&password, *pixelviewReceiveName=&name;
QPushButton *pixelviewReceiveButton=&start;
QToolButton *pixelviewReceiveBuffer=&buffer;
QCheckBox hdr; QComboBox transfer; QSpinBox nits;
QCheckBox *pixelviewReceiveHdrBox=&hdr; QComboBox *pixelviewReceiveHdrTransfer=&transfer; QSpinBox *pixelviewReceiveHdrNitsBox=&nits;
bool pixelviewReceiving=false, pixelviewReceiveIntent=false;
bool PixelviewModeBusy() const { return busy; }
bool isClosing() const { return closing; }
bool pixelviewShutdownPending=false;
int bufferRefreshes=0; void RefreshPixelviewReceiveBuffer() { ++bufferRefreshes; }
void RefreshPixelviewModes() { BODY }
};
int main(int argc,char **argv) { QApplication app(argc,argv); OBSBasic w;
w.tabs.addTab("Sending"); w.tabs.addTab("Receiving");
w.RefreshPixelviewModes(); assert(!w.sending.isHidden() && w.receiving.isHidden());
w.pixelviewReceiving=true; w.RefreshPixelviewModes(); assert(w.sending.isHidden() && !w.receiving.isHidden());
assert(w.tabs.currentIndex()==1 && w.tabs.isEnabled() && w.id.isEnabled());
w.busy=true; w.pixelviewReceiveIntent=true; w.RefreshPixelviewModes();
assert(!w.tabs.isEnabled() && !w.id.isEnabled() && !w.password.isEnabled() && !w.name.isEnabled());
assert(!w.hdr.isEnabled() && !w.transfer.isEnabled() && !w.nits.isEnabled()); // HDR is fixed per connection.
assert(w.start.isEnabled() && w.start.text()=="Stop receiving");
// The buffer is greyed out (read-only) for the whole receive, shared or not.
assert(!w.buffer.isEnabled() && w.buffer.toolTip().contains("Stop receiving"));
w.pixelviewReceiver->delay=0; w.pixelviewReceiver->current=pixelview::PixelviewReceiver::State::Ready;
w.RefreshPixelviewModes(); assert(!w.buffer.isEnabled());
w.pixelviewReceiver->delay=-1; w.pixelviewReceiver->current=pixelview::PixelviewReceiver::State::Idle;
w.closing=true; w.RefreshPixelviewModes(); assert(!w.start.isEnabled());
w.closing=false; w.busy=false; w.pixelviewReceiveIntent=false; w.RefreshPixelviewModes();
assert(w.start.text()=="Start receiving" && w.id.isEnabled());
assert(w.buffer.isEnabled() && w.bufferRefreshes > 0); // Editable again, normal tooltip restored.
assert(w.hdr.isEnabled() && !w.transfer.isEnabled() && !w.nits.isEnabled()); // Transfer and nits only with HDR ticked.
w.hdr.setChecked(true); w.RefreshPixelviewModes(); assert(w.transfer.isEnabled() && w.nits.isEnabled());
assert(w.tabs.isTabEnabled(1));
// Without the WHEP module (Windows today) Receiving stays disabled, unless already in it.
receiveModule=false; w.pixelviewReceiving=false; w.RefreshPixelviewModes();
assert(!w.tabs.isTabEnabled(1) && !w.tabs.tabToolTip(1).isEmpty());
w.pixelviewReceiving=true; w.RefreshPixelviewModes(); assert(w.tabs.isTabEnabled(1));
receiveModule=true; w.pixelviewReceiving=false; w.RefreshPixelviewModes(); assert(w.tabs.isTabEnabled(1));
}'''.replace('BODY', refresh)
        with tempfile.TemporaryDirectory() as td:
            src=pathlib.Path(td)/'ui.cpp'; src.write_text(code); binary=pathlib.Path(td)/'ui'
            subprocess.run(['clang++','-std=c++17','-fPIC',str(src),'-F'+str(qt),'-I'+str(qt/'QtWidgets.framework/Headers'),'-I'+str(qt/'QtCore.framework/Headers'),'-I'+str(qt/'QtGui.framework/Headers'),'-framework','QtWidgets','-framework','QtGui','-framework','QtCore','-Wl,-rpath,'+str(qt),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],env={**os.environ,'QT_QPA_PLATFORM':'offscreen'},check=True)

if __name__ == '__main__': unittest.main()
