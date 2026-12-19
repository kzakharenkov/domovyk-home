// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// Перевірка підпису ECDSA P-256 / SHA-256 на чистому JS (BigInt, V8).
// Apps Script не вміє перевіряти ECDSA (Utilities лише підписує RSA), тож — власна реалізація:
// лише перевірка, лише P-256, лише відкритий ключ релізів (O7, tools/publish/sign_release.py).
// Секретів тут немає — тайминг-атаки не стосуються.
// ============================================================

// Відкриті ключі релізів (X9.62 без стиснення: X, Y). Другий — запасний, на випадок
// компрометації основного (додається новим ключем без оновлення таблиць користувачів).
const RELEASE_PUBKEYS = [
  { x: "0aec6e556308d8a041bc0902d9b839e9e35a7113afb703ad83f5b186b499a95a",
    y: "e37dcfa1f27bc4bd4efc53182e367865f4a707cf4595aa5e835794dff021e523" }
];

// BigInt-літерали (0n) сервер Apps Script не приймає — константи
const BN0 = BigInt(0), BN1 = BigInt(1), BN2 = BigInt(2), BN3 = BigInt(3);

const P256 = {
  p:  BigInt("0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff"),
  a:  BigInt("0xffffffff00000001000000000000000000000000fffffffffffffffffffffffc"),
  n:  BigInt("0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551"),
  gx: BigInt("0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296"),
  gy: BigInt("0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5")
};

function ecMod_(a, m) { const r = a % m; return r >= BN0 ? r : r + m; }

function ecInv_(a, m) {                       // розширений Евклід
  let [r0, r1, s0, s1] = [ecMod_(a, m), m, BN1, BN0];
  while (r1 !== BN0) {
    const q = r0 / r1;
    [r0, r1] = [r1, r0 - q * r1];
    [s0, s1] = [s1, s0 - q * s1];
  }
  return ecMod_(s0, m);
}

// Точки в афінних координатах; null — нескінченність
function ecAdd_(P, Q) {
  const p = P256.p;
  if (!P) return Q;
  if (!Q) return P;
  let l;
  if (P[0] === Q[0]) {
    if (ecMod_(P[1] + Q[1], p) === BN0) return null;
    l = ecMod_((BN3 * P[0] * P[0] + P256.a) * ecInv_(BN2 * P[1], p), p);
  } else {
    l = ecMod_((Q[1] - P[1]) * ecInv_(Q[0] - P[0], p), p);
  }
  const x = ecMod_(l * l - P[0] - Q[0], p);
  return [x, ecMod_(l * (P[0] - x) - P[1], p)];
}

function ecMul_(k, P) {
  let R = null;
  let A = P;
  while (k > BN0) {
    if (k & BN1) R = ecAdd_(R, A);
    A = ecAdd_(A, A);
    k >>= BN1;
  }
  return R;
}

function bytesToBig_(bytes) {
  let h = "0x";
  for (let i = 0; i < bytes.length; i++) h += ((bytes[i] + 256) % 256).toString(16).padStart(2, "0");
  return bytes.length ? BigInt(h) : BN0;
}

// DER: SEQUENCE { INTEGER r, INTEGER s }
function derToRS_(der) {
  const b = der.map(x => (x + 256) % 256);
  let i = 0;
  if (b[i++] !== 0x30) throw new Error("підпис: не DER");
  if (b[i] & 0x80) i += 1 + (b[i] & 0x7f); else i++;
  const readInt = () => {
    if (b[i++] !== 0x02) throw new Error("підпис: не INTEGER");
    const len = b[i++];
    const v = bytesToBig_(b.slice(i, i + len));
    i += len;
    return v;
  };
  const r = readInt();
  const s = readInt();
  return [r, s];
}

function ecdsaVerifyKey_(hashBytes, r, s, key) {
  const n = P256.n;
  if (r <= BN0 || r >= n || s <= BN0 || s >= n) return false;
  const Q = [BigInt("0x" + key.x), BigInt("0x" + key.y)];
  const e = bytesToBig_(hashBytes);
  const w = ecInv_(s, n);
  const X = ecAdd_(ecMul_(ecMod_(e * w, n), [P256.gx, P256.gy]), ecMul_(ecMod_(r * w, n), Q));
  return !!X && ecMod_(X[0], n) === r;
}

// message — байти (масив чисел, як з Apps Script getContent()); sigBase64 — DER у base64
function verifyReleaseSignature_(messageBytes, sigBase64) {
  const hash = Utilities.computeDigest(Utilities.DigestAlgorithm.SHA_256, messageBytes);
  const [r, s] = derToRS_(Utilities.base64Decode(sigBase64.trim()));
  return RELEASE_PUBKEYS.some(k => ecdsaVerifyKey_(hash, r, s, k));
}
