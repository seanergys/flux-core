.. option:: -q, --queue=NAME

   Submit a job to a specific named queue. If a queue is not specified
   and queues are configured, then the jobspec will be modified at ingest
   to specify the default queue. If queues are not configured, then this
   option is ignored, though :man1:`flux-jobs` may display the queue
   name in its rendering of the ``{queue}`` attribute.

.. option:: -B, --bank=NAME

   Set the bank name for this job to ``NAME``. This option is equivalent
   to `--setattr=bank=NAME`, and results in the ``bank`` attribute being
   set to ``NAME`` in the submitted jobspec. However, besides the bank
   name appearing in job listing output, this option may have no effect
   if no plugin or package that supports it (such as flux-accounting)
   is installed and configured.

.. option:: --carbon-aware

   Consent to delaying this job to run at a lower carbon intensity.
   Provide a delay bound with :option:`--carbon-max-delay` or with
   ``--setattr=carbon.max-delay=SECONDS``. These options record
   ``attributes.system.carbon`` in the jobspec. They have no scheduling
   effect unless a supporting scheduler or plugin is configured.

.. option:: --carbon-max-delay=FSD

   Bound the delay allowed for carbon-aware scheduling. Requires
   :option:`--carbon-aware`. The value is a finite, non-negative duration,
   expressed in seconds or Flux Standard Duration, e.g. ``3600``, ``1h``,
   or ``1.5h``. The jobspec stores ``max-delay`` as a number of seconds.
   Unlike :option:`--time-limit`, numbers without units mean seconds.
   Zero allows no carbon-related delay; infinity is rejected.

   A scheduler or plugin implementing a carbon policy must stop deferring
   the job for carbon reasons no later than its original submission time
   plus ``max-delay``. This does not guarantee a start time: dependencies,
   requested begin time, priorities, and resource availability still apply.
   Restarting that component or receiving a new carbon-intensity forecast
   must not reset this bound. If a dependency or begin time extends beyond
   the bound, no further carbon-related delay is allowed once the job
   becomes eligible.

   For example, ``flux submit --carbon-aware --carbon-max-delay=6h ./app``
   allows carbon-related deferral for six hours after submission. The
   equivalent declaration is
   ``--setattr=carbon.aware=true --setattr=carbon.max-delay=21600``.
   An empty ``carbon`` object or ``aware=false`` records no consent. A
   ``max-delay`` without ``aware=true`` is rejected. Unknown keys inside the
   object are currently rejected to report misspelled declarations.

.. option:: -t, --time-limit=MINUTES|FSD

   Set a time limit for the job in either minutes or Flux standard duration
   (RFC 23). FSD is a floating point number with a single character units
   suffix ("s", "m", "h", or "d"). The default unit for the
   :option:`--time-limit` option is minutes when no units are otherwise
   specified. If the time limit is unspecified, the job is subject to the
   system default time limit.

.. option:: --power-aware

   Declare consent to reduced-power execution by a supporting scheduler or
   site power-management policy, including multi-criteria optimization and
   power capping. Sets ``attributes.system.power.aware`` to ``true``. This
   declaration requires a supporting policy to take effect; it does not
   change scheduling or execution on its own.
   It does not grant permission to delay the job for carbon optimization.

.. option:: --power-min-percent=PERCENT

   Set the minimum permitted power cap as a percentage of the site's
   nominal power reference. Requires :option:`--power-aware`. ``PERCENT``
   must be a finite number in ``(0,100]``. For example, ``50`` permits a cap
   down to 50 percent of the nominal reference, not a 50 percent performance
   guarantee. The reference and scope of the cap are defined by site policy.
   This is a bound on power management, not a lower bound on instantaneous
   measured consumption. If omitted, the floor is left to site policy.

   The value is stored as ``attributes.system.power.min-percent`` using
   the same percentage scale. A bound requires ``power.aware=true`` even
   when set through :option:`--setattr`. An empty ``power`` object grants
   no consent, and ``aware=false`` is valid without a bound. Unknown keys
   within ``power`` are rejected. Generic attributes are applied after the
   dedicated options, and the final declaration must satisfy this contract.

.. option:: --job-name=NAME

   Set an alternate job name for the job.  If not specified, the job name
   will default to the command or script executed for the job.

.. option:: --flags=FLAGS

   Set comma separated list of job submission flags.  The possible flags are
   ``waitable``, ``novalidate``, and ``debug``.  The ``waitable`` flag will
   allow the job to be waited on via ``flux job wait`` and similar API calls.
   The ``novalidate`` flag will inform flux to skip validation of a job's
   specification.  This may be useful for high throughput ingest of a large
   number of jobs.  Both ``waitable`` and ``novalidate`` require instance
   owner privileges.  ``debug`` will output additional debugging into the job
   eventlog.

