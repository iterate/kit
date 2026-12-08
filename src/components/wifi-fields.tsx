import type { ComponentProps } from "react";
import { skipToken, useQuery, useQueryClient } from "@tanstack/react-query";
import { EyeIcon, EyeOffIcon, PlusIcon, Trash2Icon } from "lucide-react";
import { Button } from "#/components/ui/button.tsx";
import { Field, FieldContent, FieldDescription, FieldLabel } from "#/components/ui/field.tsx";
import { Input } from "#/components/ui/input.tsx";
import {
  InputGroup,
  InputGroupAddon,
  InputGroupButton,
  InputGroupInput,
} from "#/components/ui/input-group.tsx";
import {
  Select,
  SelectContent,
  SelectGroup,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "#/components/ui/select.tsx";
import { isStatusVoice, statusVoices, type StatusVoice } from "../firmware/config-image.ts";

export const horizontalFieldClassName =
  "grid gap-2 sm:grid-cols-[8.5rem_minmax(0,1fr)] sm:items-start sm:gap-4";

export const WIFI_STORAGE_SLOTS = 5;

const EXTRA_WIFI_SLOTS_KEY = ["kit", "extra-wifi-slots"] as const;

/** The board's Wi-Fi (up to 5 credential slots) and how it says its status: the same on every setup page. */
export function WifiFields() {
  const queryClient = useQueryClient();
  const extraSlots =
    useQuery({ queryKey: EXTRA_WIFI_SLOTS_KEY, queryFn: skipToken, initialData: 0 }).data ?? 0;

  return (
    <>
      <Field className={horizontalFieldClassName}>
        <FieldLabel htmlFor="wifi-ssid" className="sm:pt-2">
          Wi-Fi network
        </FieldLabel>
        <FieldContent>
          <Input
            id="wifi-ssid"
            name="wifi-ssid"
            placeholder="Network name (SSID)"
            autoComplete="username"
            required
          />
          <FieldDescription>
            2.4 GHz only: the boards can’t join 5 GHz networks. You can store up to{" "}
            {WIFI_STORAGE_SLOTS} Wi-Fi networks for automatic failover.
          </FieldDescription>
        </FieldContent>
      </Field>

      <Field className={horizontalFieldClassName}>
        <FieldLabel htmlFor="wifi-password" className="sm:pt-2">
          Wi-Fi password
        </FieldLabel>
        <FieldContent>
          <PasswordInput id="wifi-password" name="wifi-password" autoComplete="current-password" />
          <FieldDescription>Leave empty for an open network.</FieldDescription>
        </FieldContent>
      </Field>

      {Array.from({ length: extraSlots }, (_, idx) => {
        const slot = idx + 2;
        return (
          <div key={slot} className="flex flex-col gap-3 rounded-lg border border-border/60 p-3">
            <div className="flex items-center justify-between text-xs font-medium text-muted-foreground">
              <span>Backup Wi-Fi slot {slot}</span>
              {slot === extraSlots + 1 ? (
                <Button
                  type="button"
                  variant="ghost"
                  size="sm"
                  onClick={() =>
                    queryClient.setQueryData(EXTRA_WIFI_SLOTS_KEY, Math.max(0, extraSlots - 1))
                  }
                >
                  <Trash2Icon className="size-3.5" />
                  Remove
                </Button>
              ) : null}
            </div>
            <Field className={horizontalFieldClassName}>
              <FieldLabel htmlFor={`wifi-ssid-${slot}`} className="sm:pt-2">
                SSID {slot}
              </FieldLabel>
              <FieldContent>
                <Input
                  id={`wifi-ssid-${slot}`}
                  name={`wifi-ssid-${slot}`}
                  placeholder={`Backup network ${slot} (SSID)`}
                />
              </FieldContent>
            </Field>
            <Field className={horizontalFieldClassName}>
              <FieldLabel htmlFor={`wifi-password-${slot}`} className="sm:pt-2">
                Password {slot}
              </FieldLabel>
              <FieldContent>
                <PasswordInput id={`wifi-password-${slot}`} name={`wifi-password-${slot}`} />
              </FieldContent>
            </Field>
          </div>
        );
      })}

      {extraSlots < WIFI_STORAGE_SLOTS - 1 ? (
        <div className="grid sm:grid-cols-[8.5rem_minmax(0,1fr)] sm:gap-4">
          <div className="sm:col-start-2">
            <Button
              type="button"
              variant="outline"
              size="sm"
              onClick={() =>
                queryClient.setQueryData(
                  EXTRA_WIFI_SLOTS_KEY,
                  Math.min(WIFI_STORAGE_SLOTS - 1, extraSlots + 1),
                )
              }
            >
              <PlusIcon className="size-3.5" />
              Add backup Wi-Fi ({extraSlots + 1}/{WIFI_STORAGE_SLOTS} slots)
            </Button>
          </div>
        </div>
      ) : null}

      <Field className={horizontalFieldClassName}>
        <FieldLabel htmlFor="status-voice" className="sm:pt-2">
          Status voice
        </FieldLabel>
        <FieldContent>
          <Select name="status-voice" items={statusVoices} defaultValue="spoken">
            <SelectTrigger id="status-voice" className="w-full">
              <SelectValue />
            </SelectTrigger>
            <SelectContent>
              <SelectGroup>
                {statusVoices.map((voice) => (
                  <SelectItem key={voice.value} value={voice.value}>
                    {voice.label}
                  </SelectItem>
                ))}
              </SelectGroup>
            </SelectContent>
          </Select>
          <FieldDescription>
            How the board says “Connecting to Wi-Fi”, “Ready” and “Call ended”. A board with a wake
            word also answers it with “Hello”.
          </FieldDescription>
        </FieldContent>
      </Field>
    </>
  );
}

/** Reads WifiFields (primary + up to 4 backup slots) from a submitted form. */
export function readWifiFields(form: FormData): {
  wifi: { ssid: string; password: string };
  extraWifi: Array<{ ssid: string; password: string }>;
  statusVoice: StatusVoice;
} {
  const wifi = {
    ssid: String(form.get("wifi-ssid")),
    password: String(form.get("wifi-password")),
  };
  const extraWifi: Array<{ ssid: string; password: string }> = [];
  for (let slot = 2; slot <= WIFI_STORAGE_SLOTS; slot++) {
    const rawSsid = form.get(`wifi-ssid-${slot}`);
    if (typeof rawSsid !== "string" || rawSsid.length === 0) continue;
    const rawPassword = form.get(`wifi-password-${slot}`);
    extraWifi.push({
      ssid: rawSsid,
      password: typeof rawPassword === "string" ? rawPassword : "",
    });
  }
  // Chrome offers to save it, then fills these fields next time (they're marked
  // username and current-password); an open network has nothing to keep
  if (wifi.password && "PasswordCredential" in window)
    navigator.credentials
      .store(new PasswordCredential({ id: wifi.ssid, password: wifi.password }))
      .catch((error: unknown) => console.warn("kit.wifi_not_saved", error));
  const statusVoice = String(form.get("status-voice"));
  if (!isStatusVoice(statusVoice)) throw new Error(`Unknown status voice ${statusVoice}`);
  return { wifi, extraWifi, statusVoice };
}

/** A password field with a show/hide button. Whether it shows lives in the query cache (like the
 *  wizard's flash progress), per field. */
function PasswordInput(props: ComponentProps<"input"> & { id: string }) {
  const queryClient = useQueryClient();
  const shownKey = ["kit", "password-shown", props.id];
  const shown = useQuery({ queryKey: shownKey, queryFn: skipToken, initialData: false }).data;
  return (
    <InputGroup>
      <InputGroupInput {...props} type={shown ? "text" : "password"} spellCheck={false} />
      <InputGroupAddon align="inline-end">
        <InputGroupButton
          size="icon-xs"
          aria-label="Show password"
          aria-pressed={shown}
          onClick={() => queryClient.setQueryData(shownKey, !shown)}
        >
          {shown ? <EyeOffIcon /> : <EyeIcon />}
        </InputGroupButton>
      </InputGroupAddon>
    </InputGroup>
  );
}
