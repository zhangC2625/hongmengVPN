import cryptoFramework from '@ohos.security.cryptoFramework';
import fs from '@ohos.file.fs';
import common from '@ohos.app.ability.common';

const TOKEN_FILE = '/disconnect.token';
let cachedToken: string = '';

function toHex(bytes: Uint8Array): string {
  const hex = '0123456789abcdef';
  let out = '';
  for (let i = 0; i < bytes.length; i++) {
    const b = bytes[i];
    out += hex.charAt((b >> 4) & 0x0f) + hex.charAt(b & 0x0f);
  }
  return out;
}

/**
 * Generates or reuses a per-session CSPRNG token stored in app-private filesDir.
 * Because EntryAbility must remain exported=true for the launcher, action='disconnect'
 * requires this token so third-party apps cannot forcibly tear down the VPN.
 */
export function getOrCreateDisconnectToken(context: common.Context): string {
  if (cachedToken.length === 32) {
    return cachedToken;
  }
  const path = context.filesDir + TOKEN_FILE;
  try {
    const existing = fs.readTextSync(path).trim();
    if (/^[0-9a-f]{32}$/.test(existing)) {
      cachedToken = existing;
      return cachedToken;
    }
  } catch (e) {
    // create below
  }
  try {
    const blob = cryptoFramework.createRandom().generateRandomSync(16);
    const token = toHex(blob.data);
    const file = fs.openSync(path, fs.OpenMode.CREATE | fs.OpenMode.TRUNC | fs.OpenMode.WRITE_ONLY);
    try {
      fs.writeSync(file.fd, token);
    } finally {
      fs.closeSync(file);
    }
    cachedToken = token;
    return token;
  } catch (e) {
    return '';
  }
}

export function verifyDisconnectToken(context: common.Context, provided: string): boolean {
  if (!/^[0-9a-f]{32}$/.test(provided)) {
    return false;
  }
  let expected = '';
  try {
    expected = fs.readTextSync(context.filesDir + TOKEN_FILE).trim();
  } catch (e) {
    return false;
  }
  if (expected.length !== 32) {
    return false;
  }
  let diff = 0;
  for (let i = 0; i < 32; i++) {
    diff |= expected.charCodeAt(i) ^ provided.charCodeAt(i);
  }
  return diff === 0;
}
