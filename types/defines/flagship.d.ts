/**
 * Evaluation context for targeting rules.
 * Keys are attribute names (e.g. "userId", "country"), values are the attribute values.
 */
export type FlagshipEvaluationContextValue =
  | string
  | number
  | boolean
  | null
  | FlagshipEvaluationContextValue[]
  | { [key: string]: FlagshipEvaluationContextValue };

export type FlagshipEvaluationContext = Record<
  string,
  FlagshipEvaluationContextValue
>;

export interface FlagshipEvaluationDetails<T> {
  flagKey: string;
  value: T;
  variant?: string | undefined;
  reason?: string | undefined;
  errorCode?: string | undefined;
  errorMessage?: string | undefined;
}

export type FlagshipWidenedValue<T> = T extends boolean
  ? boolean
  : T extends string
    ? string
    : T extends number
      ? number
      : T;

export interface FlagshipEvaluationError extends Error {}

/**
 * Feature flags binding for evaluating feature flags from a Cloudflare Workers script.
 *
 * On compatibility dates on or after `2027-01-12` (or with
 * `flagship_use_caller_default_for_disabled`), disabled flags return the caller's
 * `defaultValue` when provided, and typed accessors require `defaultValue` on
 * all evaluations (throwing if omitted at runtime). On earlier compatibility
 * dates or with `no_flagship_use_caller_default_for_disabled`, disabled flags return
 * the flag's configured default variation.
 *
 * @example
 * ```typescript
 * // Get a boolean flag value with a default
 * const enabled = await env.FLAGS.getBooleanValue('my-feature', false);
 *
 * // Get a flag value with evaluation context for targeting
 * const variant = await env.FLAGS.getStringValue('experiment', 'control', {
 *   userId: 'user-123',
 *   country: 'US',
 * });
 *
 * // Get full evaluation details including variant and reason
 * const details = await env.FLAGS.getBooleanDetails('my-feature', false);
 * console.log(details.variant, details.reason);
 * ```
 */
export declare abstract class Flagship {
  /**
   * Get a flag value without type checking.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Optional default value returned on evaluation failure or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   * @deprecated Use getValue() instead.
   */
  get(
    flagKey: string,
    defaultValue?: unknown,
    context?: FlagshipEvaluationContext
  ): Promise<unknown>;

  /**
   * Get a flag value, inferring its expected type from the default value.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getValue<
    T extends
      | boolean
      | string
      | number
      | Record<string, unknown>
      | unknown[],
  >(
    flagKey: string,
    defaultValue: T,
    context?: FlagshipEvaluationContext
  ): Promise<FlagshipWidenedValue<T>>;

  /**
   * Get a flag value with full evaluation details, inferring its expected type from the default value.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getDetails<
    T extends
      | boolean
      | string
      | number
      | Record<string, unknown>
      | unknown[],
  >(
    flagKey: string,
    defaultValue: T,
    context?: FlagshipEvaluationContext
  ): Promise<FlagshipEvaluationDetails<FlagshipWidenedValue<T>>>;

  /**
   * Get a boolean flag value.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getBooleanValue(
    flagKey: string,
    defaultValue: boolean,
    context?: FlagshipEvaluationContext
  ): Promise<boolean>;

  /**
   * Get a string flag value.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getStringValue(
    flagKey: string,
    defaultValue: string,
    context?: FlagshipEvaluationContext
  ): Promise<string>;

  /**
   * Get a number flag value.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getNumberValue(
    flagKey: string,
    defaultValue: number,
    context?: FlagshipEvaluationContext
  ): Promise<number>;

  /**
   * Get an object flag value.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getObjectValue<T extends object>(
    flagKey: string,
    defaultValue: T,
    context?: FlagshipEvaluationContext
  ): Promise<T>;

  /**
   * Get a boolean flag value with full evaluation details.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getBooleanDetails(
    flagKey: string,
    defaultValue: boolean,
    context?: FlagshipEvaluationContext
  ): Promise<FlagshipEvaluationDetails<boolean>>;

  /**
   * Get a string flag value with full evaluation details.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getStringDetails(
    flagKey: string,
    defaultValue: string,
    context?: FlagshipEvaluationContext
  ): Promise<FlagshipEvaluationDetails<string>>;

  /**
   * Get a number flag value with full evaluation details.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getNumberDetails(
    flagKey: string,
    defaultValue: number,
    context?: FlagshipEvaluationContext
  ): Promise<FlagshipEvaluationDetails<number>>;

  /**
   * Get an object flag value with full evaluation details.
   * @param flagKey The key of the flag to evaluate.
   * @param defaultValue Default value returned on evaluation failure, type mismatch, or disabled flags (see {@link Flagship}).
   * @param context Optional evaluation context for targeting rules.
   */
  getObjectDetails<T extends object>(
    flagKey: string,
    defaultValue: T,
    context?: FlagshipEvaluationContext
  ): Promise<FlagshipEvaluationDetails<T>>;
}
