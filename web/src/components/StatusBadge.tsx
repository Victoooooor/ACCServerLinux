/**
 * Coloured pill for instance status. Spec:
 *   green  = running
 *   yellow = paused
 *   red    = stopped
 *   gray   = created
 *   blue   = anything else (transient: starting / stopping)
 */

import { Badge } from '@/components/ui/badge'
import type { ComponentProps } from 'react'

type Props = {
  status: string
}

type Variant = ComponentProps<typeof Badge>['variant']

function variantFor(status: string): Variant {
  switch (status) {
    case 'running':
      return 'success'
    case 'paused':
      return 'warning'
    case 'stopped':
      return 'destructive'
    case 'created':
      return 'muted'
    default:
      return 'info'
  }
}

export default function StatusBadge({ status }: Props): React.ReactElement {
  return (
    <Badge variant={variantFor(status)} className="capitalize">
      {status || 'unknown'}
    </Badge>
  )
}
