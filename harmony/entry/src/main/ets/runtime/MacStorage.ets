// SPDX-License-Identifier: GPL-3.0-or-later
import { common } from '@kit.AbilityKit';
import { fileIo } from '@kit.CoreFileKit';

// The standalone build uses the desktop workspace and local IPSW flow.
export const TECH_PREVIEW: boolean = true;

export function desktopFiles(context: common.UIAbilityContext): string {
  if (!TECH_PREVIEW) { return context.filesDir; }
  const root = context.filesDir + '/preview';
  if (!fileIo.accessSync(root)) { fileIo.mkdirSync(root, true); }
  return root;
}
