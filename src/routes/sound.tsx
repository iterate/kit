import { useMutation } from "@tanstack/react-query";
import { createFileRoute, Link } from "@tanstack/react-router";
import { Volume2Icon } from "lucide-react";
import { IterateLogo } from "#/components/iterate-logo.tsx";
import { KitChrome } from "#/components/kit-chrome.tsx";
import { Button } from "#/components/ui/button.tsx";
import { Field, FieldContent, FieldDescription, FieldLabel } from "#/components/ui/field.tsx";
import { Input } from "#/components/ui/input.tsx";
import { Spinner } from "#/components/ui/spinner.tsx";
import { buildWifiAddFrames, playAcousticFrames } from "../firmware/audio-provisioning.ts";

export const Route = createFileRoute("/sound")({
  head: () => ({ meta: [{ title: "Add Wi-Fi via sound · Kit" }] }),
  component: SoundProvisioningPage,
});

function SoundProvisioningPage() {
  const sendWifi = useMutation({
    mutationFn: async ({ ssid, password }: { ssid: string; password: string }) => {
      const frames = buildWifiAddFrames(ssid, password);
      await playAcousticFrames(frames);
      return { ssid, chunks: frames.length };
    },
  });

  return (
    <KitChrome>
      <main className="flex flex-1 items-center justify-center p-6">
        <section className="flex w-full max-w-md flex-col gap-6">
          <header className="flex items-center gap-3">
            <IterateLogo className="size-9" />
            <div>
              <h1 className="text-xl font-semibold tracking-tight">Add Wi-Fi via sound</h1>
              <p className="text-xs text-muted-foreground">
                For devices already running iterate firmware — no USB cable needed.
              </p>
            </div>
          </header>

          <div className="rounded-lg border bg-muted/30 p-4 text-sm leading-relaxed text-muted-foreground">
            <p className="font-medium text-foreground">Before you play the sound</p>
            <ul className="mt-2 list-disc space-y-1 pl-4">
              <li>
                If your device is at a new house and offline, it is already listening for the setup
                sound.
              </li>
              <li>
                If it is still online, hold its action button for <strong>3 seconds</strong> until
                the light pulses cyan.
              </li>
              <li>Turn your phone or computer volume up and hold the speaker near the device.</li>
            </ul>
          </div>

          <form
            className="flex flex-col gap-4 rounded-lg border p-4"
            onSubmit={(event) => {
              event.preventDefault();
              const data = new FormData(event.currentTarget);
              const ssid = String(data.get("ssid") ?? "").trim();
              const password = String(data.get("password") ?? "");
              if (!ssid) return;
              sendWifi.mutate({ ssid, password });
            }}
          >
            <Field>
              <FieldLabel htmlFor="sound-ssid">Wi-Fi network (2.4 GHz)</FieldLabel>
              <FieldContent>
                <Input
                  id="sound-ssid"
                  name="ssid"
                  placeholder="Network name"
                  autoComplete="off"
                  required
                  maxLength={32}
                />
              </FieldContent>
            </Field>

            <Field>
              <FieldLabel htmlFor="sound-password">Wi-Fi password</FieldLabel>
              <FieldContent>
                <Input
                  id="sound-password"
                  name="password"
                  type="password"
                  placeholder="Leave blank if open"
                  autoComplete="off"
                  maxLength={64}
                />
                <FieldDescription>
                  Adds this Wi-Fi to slot 1 of 5 (aging out the oldest slot) without changing your
                  Mind sign-in. Sends as a single ~1.5 s audio burst.
                </FieldDescription>
              </FieldContent>
            </Field>

            <Button type="submit" className="w-full" disabled={sendWifi.isPending}>
              {sendWifi.isPending ? (
                <>
                  <Spinner /> Playing Wi-Fi sound…
                </>
              ) : (
                <>
                  <Volume2Icon data-icon="inline-start" />
                  Play Wi-Fi sound
                </>
              )}
            </Button>

            {sendWifi.isSuccess && (
              <p className="text-xs text-muted-foreground">
                Sent <strong>{sendWifi.data.ssid}</strong> ({sendWifi.data.chunks} burst
                {sendWifi.data.chunks === 1 ? "" : "s"}). The device will save it and restart onto
                the new Wi-Fi. Tap again if it missed it.
              </p>
            )}
            {sendWifi.error && (
              <p role="alert" className="text-xs text-destructive">
                {sendWifi.error instanceof Error ? sendWifi.error.message : String(sendWifi.error)}
              </p>
            )}
          </form>

          <p className="text-center text-xs text-muted-foreground">
            Need to flash iterate firmware for the first time or switch to a different Mind?{" "}
            <Link to="/" className="underline underline-offset-4 hover:text-foreground">
              Back to full setup
            </Link>
          </p>
        </section>
      </main>
    </KitChrome>
  );
}
