# ios-hyper / pandora Apple ID、独立 APNs 与 Mac NAC 签名工具链

本目录提供一套与 `libhakios-applecompat.dylib` + `/hakios/bin/hakios-anisetted` 配套的宿主机/Mac 侧工具，用于无 Apple SEP 硬件上打通：

1. **跳过系统设备验证 + 端侧软 Anisette（纯手机端独立运行）**
   - 手机内置 `/hakios/bin/hakios-anisetted`（`127.0.0.1:6969`，MIT `apple-auth v0.1.3` + `MbedTLS 3.6.2`，首次请求按需签发、零开机网络 I/O）。
   - `libhakios-applecompat.dylib` 集成了 `akd`/`AuthKit` BAA 豁免、GSA 与 `https://*.icloud.com`/`cloudd` 请求头双边一致、`akpu -> cku` Keychain 保护类兼容、`cdpd` 守卫与 `cloudd` 禁 HTTP/3。
2. **用 Mac 一次性签发独立 APNs 推送身份（签完即可永久关闭 Mac / VM）**
   - `mint_macos_apns_identity.sh` + `macos_apns_mint.m`：在已关 SIP 的 macOS 15 虚拟机或旧 Mac 上，通过 `/tmp` 隔离拷贝的 `apsd` 与临时钥匙串向 `albert.apple.com` 新签一套 1 年期专属 `apns_identity.p12`（不触碰宿主机 `/Library/Keychains/apsd.keychain`）。
3. **Mac 替手机做首次登录 NAC 签名（仅首次登录被 `signin/v2/login` 拦 `400 / -4411` 时按需使用）**
   - `macos_nac_relay.m` + `build_macos_nac_relay.sh`：在 Mac / macOS VM 上调用系统 `AppleAccount.framework` `AAAbsintheSigner`，通过 SSH 反向隧道给手机 `127.0.0.1:19836` 提供一次性 NAC 签名；账号落盘 `accountsd` 后删除 `nac_signer.conf` 并关掉 Mac 即可独立运行。

---

## 一、启用与紧急关闭开关（手机端）

支持 **boot-arg** 或 **SSH 动态文件** 两种启用方式（无需重刷 `system27.apfs`，所有文件均在 `boot_b-avb.img` 的 `root26-darwin.apfs` 中）：

- **一键启用全部（iCloud + APNs + Keychain + CDP + H3）**：
  - 启动参数加入 `apple_auth=1`，**或** SSH 在手机执行：
    ```sh
    mkdir -p /private/var/db/hakios-auth
    touch /private/var/db/hakios-auth/enable_auth_compat
    ```
- **仅启用单项**：启动参数分别支持 `apple_icloud=1`、`apple_apns=1`、`apple_kc=1`、`apple_cdp=1`、`apple_h3=1`。
  - 放入合法 `0600` 权限的 `apns_identity.p12` 后，`apsd` 会自动加载，无需额外开关。
- **紧急总开关（立即恢复原状）**：
  ```sh
  touch /private/var/db/hakios-auth/disable_auth_compat
  ```

---

## 二、用 Mac 一次性签发并导入独立 APNs 身份（`apns_identity.p12`）

### 1. 在已关 SIP（`csrutil status` 为 `disabled`）的 macOS 15 VM / 旧 Mac 上运行

将本目录的 `macos_apns_mint.m` 与 `mint_macos_apns_identity.sh` 拷到仓库外目录：

```bash
chmod +x ./mint_macos_apns_identity.sh
./mint_macos_apns_identity.sh --out-dir "$HOME/.local/share/pandora-apns"
```

成功输出 `PASS: modulus_match=YES` 与 `Saved (0600): .../apns_identity.p12` 后即可关闭虚拟机。

### 2. 推送到手机并设置严格权限（`0600 mobile:mobile`）

```sh
# 建议同时放到主路径与 apsd 沙箱回退路径：
scp "$HOME/.local/share/pandora-apns/apns_identity.p12" root@<手机IP>:/private/var/db/hakios-auth/apns_identity.p12
ssh root@<手机IP> '
  mkdir -p /private/var/db/hakios-auth /private/var/mobile/Library/ApplePushService
  cp /private/var/db/hakios-auth/apns_identity.p12 /private/var/mobile/Library/ApplePushService/apns_identity.p12
  chown 501:501 /private/var/db/hakios-auth/apns_identity.p12 /private/var/mobile/Library/ApplePushService/apns_identity.p12
  chmod 0600 /private/var/db/hakios-auth/apns_identity.p12 /private/var/mobile/Library/ApplePushService/apns_identity.p12
  killall apsd 2>/dev/null || true
'
```

验收（关掉 Mac/VM 后在手机 SSH 执行）：

```sh
netstat -an -p tcp | grep '\.5223'   # 预期看到 ESTABLISHED
```

> 若无法关闭 macOS SIP，可用 `sudo python3 macos_apns_probe.py --port-name com.apple.ak.aps --write-token-file /tmp/apns_token.txt` 导出静态 64 位 hex Token 放到手机 `/private/var/db/hakios-auth/apns_token.txt`（`0644`），供 Stage 1 `akd` 使用。

---

## 三、可选：Mac 替手机做首次登录 NAC 签名（`macos_nac_relay`）

仅当在手机「设置 → 登录 Apple 账户」时遇到 `setup.icloud.com/setup/signin/v2/login` 返回 `HTTP 400 / AAError -4411` 才需要临时启用一次：

1. **在 Mac / macOS VM 上编译并自检**：
   ```bash
   chmod +x ./build_macos_nac_relay.sh
   ./build_macos_nac_relay.sh
   ./macos_nac_relay --self-test
   ```
2. **启动本机回环中继**（记下控制台生成的 nonce，或用 `RW_NAC_NONCE` 指定）：
   ```bash
   RW_NAC_NONCE="replace-with-random-token-123456" ./macos_nac_relay --port 19836
   ```
3. **建立 SSH 反向隧道，把手机的 `127.0.0.1:19836` 转发到 Mac 的 `127.0.0.1:19836`**：
   ```bash
   ssh -N -R 19836:127.0.0.1:19836 root@<手机IP>
   ```
4. **在手机写入 root 属主的 `/private/var/db/hakios-auth/nac_signer.conf`（权限 `0644 root:wheel`）**：
   ```sh
   cat > /private/var/db/hakios-auth/nac_signer.conf <<'EOF'
   endpoint=127.0.0.1:19836
   nonce=replace-with-random-token-123456
   diag=1
   EOF
   chown 0:0 /private/var/db/hakios-auth/nac_signer.conf
   chmod 0644 /private/var/db/hakios-auth/nac_signer.conf
   ```
5. 在手机「设置」完成登录；登录成功后**立即删除** `/private/var/db/hakios-auth/nac_signer.conf` 并关闭 `macos_nac_relay`，日常续签与 iCloud 同步不再需要 Mac。

---

## 四、已知无 SEP 边界与安全提醒

- 严禁将 `apns_identity.p12`、`identity.der`、`activation-private.der`、`nac_signer.conf` 提交到 Git 仓库。
- 无 Apple SEP 硬件仍不支持 **iCloud 钥匙串 / 密码同步** 与 **高级数据保护（ADP）**；APNs 证书有效期约 1 年，到期后重跑一次 `mint_macos_apns_identity.sh` 即可。
