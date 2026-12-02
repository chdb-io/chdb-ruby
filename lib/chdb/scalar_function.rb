# frozen_string_literal: true

require 'date'
require 'chdb/errors'

module ChDB
  # A scalar user-defined function written in Ruby, callable from SQL once
  # registered with Database#register_scalar_function. The API follows
  # DuckDB::ScalarFunction from ruby-duckdb.
  #
  # Unlike DuckDB's per-connection functions, chDB's are process-wide: a
  # registered function is visible to every connection and stays registered
  # after the database is closed, until Database#drop_scalar_function.
  #
  #   sf = ChDB::ScalarFunction.create(name: :plus_one, return_type: 'Int64', parameter_type: 'Int64') { |x| x + 1 }
  #   db.register_scalar_function(sf)
  #   db.execute('SELECT plus_one(41)') # => [["42"]]
  class ScalarFunction # rubocop:disable Metrics/ClassLength
    # The ClickHouse types whose values convert to and from Ruby ones.
    BASE_TYPES = {
      'Bool' => :bool,
      'Int8' => :int, 'Int16' => :int, 'Int32' => :int, 'Int64' => :int,
      'UInt8' => :uint, 'UInt16' => :uint, 'UInt32' => :uint, 'UInt64' => :uint,
      'Float32' => :float, 'Float64' => :float, 'BFloat16' => :float,
      'String' => :string,
      'Date' => :date, 'Date32' => :date
    }.freeze
    WRAPPED_TYPE = /\A(Nullable|LowCardinality)\(\s*(.*?)\s*\)\z/m
    DATETIME_TYPE = /\ADateTime(?:\(\s*'[^']*'\s*\))?\z/
    DATETIME64_TYPE = /\ADateTime64\(\s*(\d)\s*(?:,\s*'[^']*'\s*)?\)\z/
    SUPPORTED_TYPES = 'Bool, Int8 to Int64, UInt8 to UInt64, Float32, Float64, BFloat16, String, Date, Date32, ' \
                      'DateTime and DateTime64, also in Nullable or LowCardinality'
    private_constant :BASE_TYPES, :WRAPPED_TYPE, :DATETIME_TYPE, :DATETIME64_TYPE, :SUPPORTED_TYPES

    # Creates and configures a scalar function in one call.
    #
    # parameter_type or parameter_types (an Array) declare the arguments, and
    # return_type the result, as ClickHouse type names. null_handling passes
    # NULL arguments to the block as nil instead of skipping their rows,
    # volatile evaluates the function for every row even with constant
    # arguments, binary_strings passes String arguments as binary
    # (ASCII-8BIT) strings, and batch calls the block once per batch with an
    # Array of values per argument instead of once per row.
    #
    #   ChDB::ScalarFunction.create(name: :add, return_type: 'Int64', parameter_types: %w[Int64 Int64]) { |a, b| a + b }
    def self.create( # rubocop:disable Metrics/ParameterLists,Metrics/CyclomaticComplexity,Metrics/PerceivedComplexity
      name:, return_type:, parameter_type: nil, parameter_types: nil,
      null_handling: false, volatile: false, binary_strings: false, batch: false, &block
    )
      raise ArgumentError, 'Block required' unless block
      raise ArgumentError, 'Cannot specify both parameter_type and parameter_types' if parameter_type && parameter_types

      function = new
      function.name = name
      function.return_type = return_type
      (parameter_type ? [parameter_type] : Array(parameter_types)).each { |type| function.add_parameter(type) }
      function.set_special_handling if null_handling
      function.set_volatile if volatile
      function.set_binary_strings if binary_strings
      function.set_function(batch: batch, &block)
    end

    attr_reader :name, :parameter_types, :return_type

    def initialize
      @name = nil
      @parameter_types = []
      @return_type = nil
      @result_layout = nil
      @function = nil
      @batch = false
      @special_handling = false
      @volatile = false
      @binary_strings = false
    end

    def name=(value)
      raise TypeError, "#{value.class} is not a String or Symbol" unless value.is_a?(String) || value.is_a?(Symbol)

      @name = value.to_s.dup.freeze
    end

    # Adds a parameter of a ClickHouse type, e.g. 'Int64' or 'Nullable(String)'.
    # Nullable means the same as its base type here: whether the function sees
    # NULLs is up to set_special_handling.
    def add_parameter(type)
      @parameter_types << check_type(type, 'parameter').first
      self
    end

    # Sets the ClickHouse type of the result, e.g. 'Float64'. Only a Nullable
    # type lets the function return nil.
    def return_type=(type)
      @return_type, @result_layout = check_type(type, 'return')
    end

    # Passes NULL arguments to the function as nil. By default chDB skips the
    # rows with a NULL argument, which yield NULL, and the result is Nullable.
    def set_special_handling
      @special_handling = true
      self
    end

    # Evaluates the function for every row, even with constant arguments, like
    # rand(). By default chDB may evaluate a call with constant arguments, such
    # as one without arguments, once for all rows.
    def set_volatile
      @volatile = true
      self
    end

    # Passes String arguments as binary (ASCII-8BIT) strings instead of UTF-8
    # ones, for values that are not valid UTF-8, which otherwise fail the query.
    def set_binary_strings
      @binary_strings = true
      self
    end

    # Sets the block that computes the function. It gets the values of one row
    # and returns the result, or with batch: true it gets an Array of values per
    # argument and returns an Array with a result per row.
    def set_function(batch: false, &block)
      raise ArgumentError, 'block is required' unless block

      @function = block
      @batch = batch ? true : false
      self
    end

    def special_handling?
      @special_handling
    end

    def volatile?
      @volatile
    end

    def binary_strings?
      @binary_strings
    end

    def batch?
      @batch
    end

    private

    attr_reader :result_layout

    # [name, [kind, precision, nullable]] of a supported ClickHouse type.
    def check_type(type, what)
      text = type.to_s.strip if type.is_a?(String) || type.is_a?(Symbol)
      layout = text && layout_of(text, false)
      raise InvalidArgumentException, "unsupported #{what} type #{type.inspect}: use #{SUPPORTED_TYPES}" unless layout

      [text.dup.freeze, layout]
    end

    def layout_of(text, nullable)
      if (wrapped = WRAPPED_TYPE.match(text))
        return layout_of(wrapped[2], nullable || wrapped[1] == 'Nullable')
      end
      return [BASE_TYPES[text], 0, nullable] if BASE_TYPES.key?(text)
      return [:time, 0, nullable] if DATETIME_TYPE.match?(text)

      precision = DATETIME64_TYPE.match(text)&.[](1)
      [:time, precision.to_i, nullable] if precision
    end

    def initialize_copy(source)
      super
      @parameter_types = @parameter_types.dup
    end

    # What Database#register_scalar_function hands to chDB: a frozen copy, so
    # that changing this object afterwards does not change the registered one.
    def registration
      raise InvalidArgumentException, 'a scalar function needs a name' unless @name
      raise InvalidArgumentException, "scalar function #{@name} needs a return type" unless @return_type
      raise InvalidArgumentException, "scalar function #{@name} needs a block: call set_function" unless @function
      if @batch && @parameter_types.empty?
        raise InvalidArgumentException, "batch scalar function #{@name} needs a parameter to tell its batch size"
      end

      copy = dup
      copy.parameter_types.freeze
      copy.freeze
    end

    # Called by the extension for every batch, with an Array of values per
    # argument: returns the Array of results.
    def evaluate(columns, rows)
      values = if @batch
                 @function.call(*columns)
               else
                 evaluate_rows(columns, rows)
               end
      raise TypeError, "a batch function must return an Array, not #{values.class}" unless values.is_a?(Array)
      raise ArgumentError, "the function returned #{values.size} values for #{rows} rows" unless values.size == rows

      values
    end

    def evaluate_rows(columns, rows)
      case columns.size
      when 0 then Array.new(rows) { @function.call }
      when 1 then columns.first.map { |value| @function.call(value) }
      else columns.first.zip(*columns.drop(1)).map { |values| @function.call(*values) }
      end
    end
  end
end
