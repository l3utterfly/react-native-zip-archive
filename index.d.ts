import { NativeEventSubscription } from "react-native";

declare module "react-native-zip-archive" {
  export enum EncryptionMethods {
    STANDARD = "STANDARD",
    AES_128 = "AES-128",
    AES_256 = "AES-256",
  }

  export const DEFAULT_COMPRESSION: number;
  export const NO_COMPRESSION: number;
  export const BEST_SPEED: number;
  export const BEST_COMPRESSION: number;

  export function isPasswordProtected(source: string): Promise<boolean>;

  export function zip(
    source: string | string[],
    target: string,
    compressionLevel?: number
  ): Promise<string>;

  export function zipWithPassword(
    source: string | string[],
    target: string,
    password: string,
    encryptionMethod?: EncryptionMethods,
    compressionLevel?: number
  ): Promise<string>;

  /** Layla: one input of {@link zipSources}. */
  export type ZipSource = {
    /** File or directory to read; null adds only an empty directory called `name`. */
    path: string | null;
    /** '/'-separated path inside the archive. '' puts a directory's contents at the root. */
    name: string;
    /** Directories only: false adds the top-level files and skips subdirectories. */
    recursive: boolean;
    /** Directories only: when set, keep only files whose names end with one of these. */
    suffixes: readonly string[] | null;
  };

  /**
   * Layla: streams every source into one archive without staging copies. Parent directory
   * entries are implied and de-duplicated; duplicate files reject. Symbolic links are
   * followed (a directory link back to one of its ancestors rejects). Missing sources reject.
   * The archive is written beside `target` and renamed over it when complete.
   */
  export function zipSources(
    sources: readonly ZipSource[],
    target: string,
    compressionLevel?: number
  ): Promise<string>;

  export function unzip(source: string, target: string, charset?: string): Promise<string>;
  export function unzipWithPassword(source: string, target: string, password: string): Promise<string>;
  export function unzipAssets(assetPath: string, target: string): Promise<string>;

  export function subscribe(
    callback: ({ progress, filePath }: { progress: number; filePath: string }) => void
  ): NativeEventSubscription;

  export function getUncompressedSize(source: string, charset?: string): Promise<number>;
}
