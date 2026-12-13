# com.webos.service.esim — Luna Service API reference

`luneos-esim-adapter` exposes eSIM (GSMA SGP.22) profile management to
LuneOS applications as the luna-service2 service **`com.webos.service.esim`**.

    eUICC ──APDU──▶ ofono (org.ofono.EuiccManager) ──D-Bus──▶ lpac ──▶ luneos-esim-adapter ──LS2──▶ apps
                    ofono (org.ofono.SimManager)   ──D-Bus──────────────▶

Two different things are going on, and it helps to keep them apart:

* **Profiles** are SGP.22 — a protocol conversation between the eUICC and the
  operator's SM-DP+ server. That is [lpac](https://github.com/estkme-group/lpac)'s
  job; this service runs it and parses its JSON.
* **The card** — whether an eUICC exists, which physical slot it is in, which
  slot the modem is using — is ofono's, read over D-Bus directly.

lpac is always run with `LPAC_APDU=ofono`, so APDUs travel through ofono rather
than around it, and telephony keeps working while profiles are managed.

All methods are registered on the root category, so the full method URI is
`luna://com.webos.service.esim/<method>`.

| Method | Kind | Purpose |
|---|---|---|
| [`getStatus`](#getstatus) | query, subscribable | Whether eSIM is usable, and slot state |
| [`getChipInfo`](#getchipinfo) | query | EID, firmware, free space |
| [`getProfiles`](#getprofiles) | query | Installed profiles |
| [`downloadProfile`](#downloadprofile) | operation, subscribable | Install a profile from an activation code |
| [`enableProfile`](#enableprofile) | operation | Make a profile the active SIM |
| [`disableProfile`](#disableprofile) | operation | Deactivate a profile |
| [`deleteProfile`](#deleteprofile) | operation | Remove a profile permanently |
| [`setProfileNickname`](#setprofilenickname) | operation | Rename a profile locally |
| [`setActiveSlot`](#setactiveslot) | operation | Choose which physical card slot the modem uses |

## Conventions

**Replies.** Every reply carries `returnValue` (boolean). Failures from lpac
carry up to three fields:

```json
{ "returnValue": false, "errorCode": -1,
  "errorText": "es9p_authenticate_client", "errorDetail": "Invalid" }
```

`errorText` is lpac's own message. For a network step that is the name of the
SGP.22 function that failed, and `errorDetail` is the far end's reason for
refusing it — `"Invalid"`, `"Refused"`, `"NoEligibleProfile"`. For a card step
`errorText` is already the reason, e.g. `"campaign resource pool is empty"` or
`"install_failed_due_to_iccid_already_exists_on_euicc"`, and there is no detail.

A step name on its own means nothing to a user, so a UI should translate the
common ones rather than print them: `es9p_initiate_authentication` is "cannot
reach the server", `es9p_authenticate_client` is "the operator would not accept
this activation code", `es10b_load_bound_profile_package` is "the chip refused
the profile, most likely out of space".

Every lpac failure is also logged to the journal, as `lpac <command> failed
(<errorCode>): <errorText> (<errorDetail>)` — the command words only
(`profile download`), never the arguments, so an activation code does not end
up in a log.

`errorDetail` is absent when lpac reported no data. Failures raised by the
service itself carry only `errorText`. Two generic errors can come back from any
method taking parameters: `"Malformed json."` and `"Invalid parameters."`.

**A stale channel.** `errorText: "euicc_init"` means lpac could not open a
logical channel to the eUICC's ISD-R. The usual cause is a channel some earlier
open left behind: ofono gave up on it, the modem opened it anyway, and the
eUICC allows one. The service then looks for it on channels 1 to 3 — a channel
that answers GetEuiccData is the ISD-R's — closes it, and runs lpac once more,
holding back other lpac runs meanwhile. A channel held for another applet (an
ISIM) is left alone. A download is not run again: the error comes back, and the
user's next try finds the channel closed.

**Asynchronous methods.** Everything that touches the card runs lpac as a child
process and replies when it exits, not immediately. `getChipInfo` and
`getProfiles` take about a second. `downloadProfile` talks to a remote server
and can take a minute or more.

**Subscriptions.** `getStatus` accepts `"subscribe": true` and pushes the same
payload when ofono's SIM properties change — which covers both slot switches
and profile enables. Changes are gathered for 300 ms, and a status the
subscribers already have is not sent again, so every push is news. `downloadProfile` accepts `"subscribe": true` to
receive progress.

```
luna-send -i -n 5 luna://com.webos.service.esim/getStatus '{"subscribe":true}'
```

**Availability.** A device with no eUICC is a normal state, not an error:
`getStatus` reports `"available": false`. That happens when no modem exposes
`org.ofono.EuiccManager`, which in turn means either the SIM driver cannot open
logical channels, or — on a multi-slot device — the eUICC is not the active slot.

---

## getStatus

Card and slot state. Cheap: this is D-Bus only, no lpac.

**Parameters**

| Name | Type | Required | Meaning |
|---|---|---|---|
| `subscribe` | boolean | no | Push updates on SIM property changes |

**Reply**

```json
{
    "returnValue": true,
    "available": true,
    "modemPath": "/ril_0",
    "slotCount": 2,
    "activeSlot": 2,
    "simPresent": true,
    "iccid": "8944476500018274378"
}
```

| Field | Meaning |
|---|---|
| `available` | A modem exposes `org.ofono.EuiccManager` — eSIM is usable |
| `modemPath` | ofono modem object path |
| `slotCount` | Physical card slots the modem knows about |
| `activeSlot` | Which one is mapped to the modem, **1-based** |
| `simPresent` | Whether the active slot has a usable card |
| `iccid` | ICCID of the currently active SIM, i.e. the enabled profile |

Only `returnValue` and `available` are guaranteed; the rest are absent when
`available` is false, and `slotCount`/`activeSlot` are absent on drivers that
cannot report slots.

Note `simPresent` can be false while an eUICC is perfectly healthy: an eUICC
with no *enabled* profile presents no UICC application.

## Reading the card: getChipInfo and getProfiles

Both are read whenever a caller looks at the card, and each is an lpac run with
a logical channel of its own, so the service spares the card:

* A read that arrives while the same read is running joins it and gets its
  reply; there is one lpac run for all of them.
* A read that failed is not run again for a while. Until then callers get the
  same failure at once, with `"retryAfter"`: the seconds until lpac will be
  tried again. The wait is 10 s, doubling up to 5 minutes while the read keeps
  failing. A change in `getStatus`, a profile action or slot switch that
  worked, or a read that worked, starts it over.

```json
{ "returnValue": false, "errorCode": -1,
  "errorText": "es10c_get_profiles_info", "retryAfter": 8 }
```

## getChipInfo

Identity and capabilities of the eUICC itself, from `lpac chip info`. The EID
identifies the chip, not any profile, and does not change.

**Parameters** — none.

**Reply**

```json
{
    "returnValue": true,
    "result": {
        "eidValue": "89049032000001000000022582603733",
        "EuiccConfiguredAddresses": { "defaultDpAddress": "...", "rootDsAddress": "..." },
        "EUICCInfo2": {
            "profileVersion": "2.0.0",
            "euiccFirmwareVer": "1.3.0",
            "extCardResource": { "installedApplication": 1, "freeNonVolatileMemory": 1077056 },
            "euiccCiPKIdListForVerification": [ "81370f51...", "b60f0b89..." ]
        }
    }
}
```

`result` is lpac's payload unchanged. Two fields are more useful than they look:

* `freeNonVolatileMemory` — profiles are tens of kB; this is what limits how
  many fit.
* `euiccCiPKIdListForVerification` — the certificate issuers this chip trusts.
  A profile signed by a CI not in this list cannot be installed, which is why
  SGP.26 *test* SM-DP+ servers do not work on retail hardware.

## getProfiles

**Parameters** — none.

**Reply**

```json
{
    "returnValue": true,
    "result": [
        {
            "iccid": "8944476500018274378",
            "isdpAid": "a0000005591010ffffffff8900001200",
            "profileState": "enabled",
            "profileNickname": null,
            "serviceProviderName": "BetterRoaming",
            "profileName": "BetterRoaming",
            "profileClass": "operational"
        }
    ]
}
```

`profileState` is `"enabled"` or `"disabled"`. At most one profile is enabled at
a time. `profileClass` `"test"` marks factory test profiles, which are normally
present from the factory and cannot be used for service.

## downloadProfile

Downloads and installs a profile from an operator's activation code. This is the
long one — a dozen round trips to the SM-DP+.

**Parameters**

| Name | Type | Required | Meaning |
|---|---|---|---|
| `smdp` | string | yes | SM-DP+ address, e.g. `rsp.truphone.com` |
| `activationCode` | string | yes | Matching ID from the operator |
| `confirmationCode` | string | no | Only if the operator issued one |
| `subscribe` | boolean | no | Receive progress updates |

An operator's QR code contains an SGP.22 activation code,
`LPA:1$<smdp>$<activationCode>[$<smdpOid>[$<confirmationCodeRequired>]]`. The
confirmation code itself is never in the QR: when the last field is `1` the
operator issues it separately (by e-mail, SMS or on its web page).

**Progress updates** (subscribers only) name the SGP.22 step in flight:

```json
{ "returnValue": true, "stage": "es9p_initiate_authentication" }
```

The sequence is roughly `es10b_get_euicc_challenge_and_info` →
`es9p_initiate_authentication` → `es10b_authenticate_server` →
`es9p_authenticate_client` → `es8p_meatadata_parse` → `es10b_prepare_download`
→ `es9p_get_bound_profile_package` → `es10b_load_bound_profile_package`.

**Reply** — `returnValue: true` on success, with lpac's payload in `result`.

Three things worth telling the user before calling this:

* It needs a working internet connection *before* the profile exists — WiFi.
* An activation code can normally only be used **once**. A failed download
  usually means the operator has to reissue it.
* Some plans start their validity window at install rather than first use.

Failures arrive as `errorText` from the SM-DP+ or the card, e.g.
`"Refused"` (code already used or unknown) or
`"install_failed_due_to_iccid_already_exists_on_euicc"` (this exact profile is
already installed).

## enableProfile

Makes a profile the active SIM. Any currently enabled profile is disabled first.

**Parameters** — `iccid` (string, required).

**The card is reset afterwards.** The eUICC applies a profile change only when
the card is reset, and the modem does not do that by itself. Once lpac has
switched the profile, the service asks ofono to power the card down and up
(`org.ofono.EuiccManager.ResetCard`) and replies when that is done. The card
then disappears from ofono for a few seconds and comes back with the new
profile; `getStatus` subscribers see both changes.

The reply says whether the reset happened:

```json
{ "returnValue": true, "cardReset": true }
```

`cardReset: false` comes with `cardResetError`, ofono's reason — for example
on an ofono without `ResetCard`, or a modem that cannot power the card. The
profile change has still been made, but takes effect only after a reboot.

## disableProfile

**Parameters** — `iccid` (string, required).

Leaves the eUICC with no enabled profile, which presents no UICC application —
ofono will report `simPresent: false`. The card is reset afterwards and the
reply carries `cardReset`, as for [`enableProfile`](#enableprofile).

## deleteProfile

Removes a profile permanently. Most profiles cannot be re-downloaded, so this
usually destroys the subscription.

**Parameters** — `iccid` (string, required).

An enabled profile normally cannot be deleted; disable it first.

## setProfileNickname

Local label only — nothing is sent to the operator.

**Parameters** — `iccid` (string, required), `nickname` (string, required).

## setActiveSlot

Chooses which physical card slot the modem uses. Only meaningful when
`getStatus` reports `slotCount` greater than 1.

**Parameters** — `slot` (integer, required, **1-based**, matching `activeSlot`).

On a device where the eUICC is a second physical slot behind a single logical
modem, this is the difference between the eUICC being reachable and not.

**Failures.** Switching twice in quick succession fails while the card is still
being re-read — leave several seconds between switches, and treat a failure as
"try again shortly" rather than a hardware fault. On drivers that cannot report
slots, ofono answers `not implemented`.
