/**
 * Create-instance page. Wraps the shared InstanceConfigForm with a
 * POST mutation, redirects to the detail page on success.
 */

import { useNavigate } from 'react-router-dom'
import { useMutation } from '@tanstack/react-query'
import { toast } from 'sonner'
import { createInstance } from '@/api/instances'
import { ApiError } from '@/api/client'
import { InstanceSchema } from '@/schemas'
import InstanceConfigForm, { type InstanceFormValues } from '@/components/InstanceConfigForm'

export default function CreateInstancePage(): React.ReactElement {
  const navigate = useNavigate()

  const mutation = useMutation({
    mutationFn: (values: InstanceFormValues) =>
      createInstance({
        name: values.name,
        idleTimeoutSeconds: values.idleTimeoutSeconds,
        pollRateSeconds: values.pollRateSeconds,
        // Re-parse through the schema so zod fills any defaulted fields
        // (configVersion: 1, etc) the user never touched.
        config: InstanceSchema.parse(values.config),
      }),
    onSuccess: (detail) => {
      toast.success(`Instance “${detail.name}” created`)
      navigate(`/instances/${detail.id}`, { replace: true })
    },
    onError: (err) => {
      const msg = err instanceof ApiError ? (err.serverMessage() ?? err.message) : String(err)
      toast.error(`Create failed: ${msg}`)
    },
  })

  return (
    <div className="space-y-6 p-6">
      <div>
        <h1 className="font-heading text-2xl font-semibold tracking-tight">New instance</h1>
        <p className="text-muted-foreground mt-1 text-sm">
          Configure the seven ACC server JSON sections + lifecycle metadata. Defaults match
          accServer's blank-install values; override what you need.
        </p>
      </div>
      <InstanceConfigForm
        submitting={mutation.isPending}
        submitLabel="Create"
        onSubmit={(values) => mutation.mutate(values)}
      />
    </div>
  )
}
