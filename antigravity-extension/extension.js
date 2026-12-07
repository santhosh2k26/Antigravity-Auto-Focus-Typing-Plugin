const vscode = require('vscode');
const { spawn, exec } = require('child_process');
const fs = require('fs');
const path = require('path');

let helperChild = null;
let extensionPathRef = '';

function getHelperPath() {
  const cfg = vscode.workspace.getConfiguration('antigravityAutoFocus');
  const configured = (cfg.get('helperExePath') || '').trim();
  if (configured && fs.existsSync(configured)) {
    return configured;
  }

  if (extensionPathRef) {
    const bundled = path.join(
      extensionPathRef,
      'bin',
      'win32-x64',
      'flutter_application_1.exe'
    );
    if (fs.existsSync(bundled)) {
      return bundled;
    }
  }

  return null;
}

function isHelperRunning(callback) {
  if (process.platform !== 'win32') {
    callback(false);
    return;
  }
  exec('tasklist /FI "IMAGENAME eq flutter_application_1.exe" /NH', (err, stdout) => {
    if (err || !stdout) {
      callback(false);
      return;
    }
    callback(stdout.toLowerCase().includes('flutter_application_1.exe'));
  });
}

function launchHelper(forceBringToFront = false) {
  const exePath = getHelperPath();
  if (!exePath) {
    if (forceBringToFront) {
      vscode.window.showWarningMessage(
        'Antigravity Auto Focus & Sound executable was not found in the extension bundle.'
      );
    }
    return;
  }

  if (process.platform !== 'win32') {
    return;
  }

  isHelperRunning((running) => {
    // The native executable also enforces a single-instance Win32 mutex and
    // brings the existing window to front when launched with forceBringToFront.
    if (running && !forceBringToFront) {
      return;
    }
    try {
      const child = spawn(exePath, [], {
        cwd: path.dirname(exePath),
        detached: true,
        stdio: 'ignore',
      });
      child.unref();
      if (!running) {
        helperChild = child;
      }
    } catch (e) {
      if (forceBringToFront) {
        vscode.window.showErrorMessage(
          `Failed to launch Antigravity Auto Focus & Sound: ${e.message}`
        );
      }
    }
  });
}

function stopHelperProcess() {
  return new Promise((resolve) => {
    if (process.platform !== 'win32') {
      resolve();
      return;
    }
    helperChild = null;
    exec('taskkill /IM flutter_application_1.exe /F', () => resolve());
  });
}

function activate(context) {
  extensionPathRef = context.extensionPath;

  const statusBarItem = vscode.window.createStatusBarItem(
    vscode.StatusBarAlignment.Right,
    100
  );
  statusBarItem.text = '$(sparkle) Auto Focus & Sound';
  statusBarItem.tooltip = 'Click to open Antigravity Auto Focus & Sound';
  statusBarItem.command = 'antigravityAutoFocus.openApp';
  statusBarItem.show();

  const openCmd = vscode.commands.registerCommand(
    'antigravityAutoFocus.openApp',
    () => launchHelper(true)
  );

  const focusCmd = vscode.commands.registerCommand(
    'antigravityAutoFocus.focusChat',
    async () => {
      try {
        await vscode.commands.executeCommand('antigravity.panel.focus');
      } catch (_) {}
    }
  );

  const restartCmd = vscode.commands.registerCommand(
    'antigravityAutoFocus.restartHelper',
    async () => {
      await stopHelperProcess();
      launchHelper(true);
    }
  );

  const stopCmd = vscode.commands.registerCommand(
    'antigravityAutoFocus.stopHelper',
    async () => {
      await stopHelperProcess();
      vscode.window.showInformationMessage(
        'Antigravity Auto Focus & Sound background helper stopped.'
      );
    }
  );

  context.subscriptions.push(
    statusBarItem,
    openCmd,
    focusCmd,
    restartCmd,
    stopCmd
  );

  const cfg = vscode.workspace.getConfiguration('antigravityAutoFocus');
  if (cfg.get('autoLaunchHelper', true)) {
    launchHelper(false);
  }
}

async function deactivate() {
  const cfg = vscode.workspace.getConfiguration('antigravityAutoFocus');
  if (cfg.get('stopOnDeactivate', true)) {
    await stopHelperProcess();
  }
}

module.exports = { activate, deactivate };
